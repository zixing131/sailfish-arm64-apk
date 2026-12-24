// Qt 5.6 passes a wl_display to eglGetDisplay; Gecko/EmbedLite dlopens libEGL.so / libEGL.so.1
// and looks up EGL functions via dlsym or eglGetProcAddress. Route all EGL display creation
// through ANGLE's Vulkan-on-Wayland backend so Qt and Gecko share the exact same EGLDisplay
// and hardware WebRender shaders link cleanly on Turnip (Adreno) and PanVK (Mali).
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_angle_egl = NULL;
static PFNEGLGETPROCADDRESSPROC g_real_gpa = NULL;
static PFNEGLGETPLATFORMDISPLAYPROC g_real_get_platform_display = NULL;
static PFNEGLGETPLATFORMDISPLAYEXTPROC g_real_get_platform_display_ext = NULL;
static PFNEGLSWAPINTERVALPROC g_real_swap_interval = NULL;
static PFNEGLSWAPBUFFERSPROC g_real_swap_buffers = NULL;
static EGLNativeDisplayType g_cached_wl_display = (EGLNativeDisplayType)0;

// Track each thread's primary non-WebGL GLES 3 context (Gecko RenderThread::SingletonGL)
// so EmbedLite's offscreen WebRender GLContext created on the same thread with share=NULL
// joins the same EGL share group and can access WrShaders objects.
struct SharedGles3Slot {
    long tid;
    EGLDisplay dpy;
    EGLContext ctx;
    EGLConfig cfg;
};
static pthread_mutex_t g_share_mu = PTHREAD_MUTEX_INITIALIZER;
static struct SharedGles3Slot g_shared_gles3[8];

static long cur_tid(void) { return (long)syscall(SYS_gettid); }

static void *angle_egl_handle(void) {
    if (g_angle_egl) return g_angle_egl;
    pthread_mutex_lock(&g_init_mu);
    if (!g_angle_egl) {
        g_angle_egl = dlopen("libangle-egl.so", RTLD_NOW | RTLD_LOCAL);
        if (g_angle_egl) {
            g_real_gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(g_angle_egl, "eglGetProcAddress");
            g_real_get_platform_display = (PFNEGLGETPLATFORMDISPLAYPROC)dlsym(g_angle_egl, "eglGetPlatformDisplay");
            g_real_get_platform_display_ext = (PFNEGLGETPLATFORMDISPLAYEXTPROC)dlsym(g_angle_egl, "eglGetPlatformDisplayEXT");
            g_real_swap_interval = (PFNEGLSWAPINTERVALPROC)dlsym(g_angle_egl, "eglSwapInterval");
            g_real_swap_buffers = (PFNEGLSWAPBUFFERSPROC)dlsym(g_angle_egl, "eglSwapBuffers");
        }
    }
    pthread_mutex_unlock(&g_init_mu);
    return g_angle_egl;
}

static void *angle_sym(const char *name) {
    void *h = angle_egl_handle();
    if (!h) return NULL;
    void *p = dlsym(h, name);
    if (!p && g_real_gpa) p = (void *)g_real_gpa(name);
    return p;
}

__attribute__((constructor)) static void angle_wayland_init(void) {
    angle_egl_handle();
}

static EGLDisplay get_angle_wayland_display(void *native_display) {
    if (native_display) {
        g_cached_wl_display = (EGLNativeDisplayType)native_display;
    } else if (g_cached_wl_display) {
        native_display = (void *)g_cached_wl_display;
    }
    angle_egl_handle();
    if (!g_real_get_platform_display) return EGL_NO_DISPLAY;
    const EGLAttrib attrs[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
        EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE, EGL_PLATFORM_WAYLAND_KHR,
        EGL_NONE
    };
    return g_real_get_platform_display(EGL_PLATFORM_ANGLE_ANGLE, native_display, attrs);
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType display) {
    return get_angle_wayland_display((void *)display);
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list) {
    if (platform == EGL_PLATFORM_WAYLAND_KHR || platform == EGL_PLATFORM_SURFACELESS_MESA) {
        return get_angle_wayland_display(native_display);
    }
    angle_egl_handle();
    if (!g_real_get_platform_display) return EGL_NO_DISPLAY;
    return g_real_get_platform_display(platform, native_display, attrib_list);
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    if (platform == EGL_PLATFORM_WAYLAND_EXT || platform == EGL_PLATFORM_SURFACELESS_MESA) {
        return get_angle_wayland_display(native_display);
    }
    angle_egl_handle();
    if (!g_real_get_platform_display_ext) return EGL_NO_DISPLAY;
    return g_real_get_platform_display_ext(platform, native_display, attrib_list);
}

// QtWaylandClient already throttles commits via wl_surface_frame; avoid a second FIFO wait inside ANGLE.
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval) {
    (void)interval;
    angle_egl_handle();
    return g_real_swap_interval ? g_real_swap_interval(d, 0) : EGL_TRUE;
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
    struct SurfacePace {
        EGLSurface surf;
        long long next_deadline;
    };
    static _Thread_local int (*consume_direct_skip)(void);
    static _Thread_local int checked_direct;
    static _Thread_local int reported, init_pace;
    static _Thread_local long long clamp_us;
    static _Thread_local struct SurfacePace pace_slots[8];
    static _Thread_local int pace_rr;
    if (!checked_direct) {
        checked_direct = 1;
        consume_direct_skip = (int (*)(void))dlsym(RTLD_DEFAULT, "sfos_direct_consume_skip_swap");
    }
    if (consume_direct_skip && consume_direct_skip()) {
        return EGL_TRUE;
    }
    angle_egl_handle();
    if (!init_pace) {
        init_pace = 1;
        const char *no_sleep = getenv("SFOS_NO_SWAP_SLEEP");
        const char *loop = getenv("QSG_RENDER_LOOP");
        // Never nanosleep inside eglSwapBuffers on Qt's basic (GUI-thread) render loop:
        // sleeping on the GUI thread stalls touch/Gecko IPC and causes 60Hz->30Hz VSync beats.
        // Lipstick's wl_surface_frame + Android Choreographer already own VSync pacing.
        if ((no_sleep && no_sleep[0] == '1') || (loop && strcmp(loop, "basic") == 0)) {
            clamp_us = 0;
        } else {
            const char *ref = getenv("SFOS_REFRESH_MHZ");
            long long mhz = ref ? atoll(ref) : 120000LL;
            if (mhz < 60000LL) mhz = 60000LL;
            if (mhz > 144000LL) mhz = 144000LL;
            // Only cap runaway unthrottled bursts safely above display refresh so 60/120/144 Hz
            // Wayland frame pacing never collides with timer jitter.
            long long target_us = 1000000000LL / mhz;
            clamp_us = target_us > 3500 ? (target_us - 1500) : target_us;
        }
    }
    if (!g_real_swap_buffers || !g_real_swap_buffers(d, s)) return EGL_FALSE;
    if (!reported) {
        const GLubyte *renderer = glGetString(GL_RENDERER);
        if (renderer) {
            fprintf(stderr, "SFOS_GPU_SWAP=%s\n", renderer);
            fflush(stderr);
            reported = 1;
        }
    }
    if (clamp_us > 0) {
        struct SurfacePace *slot = NULL;
        for (int i = 0; i < 8; ++i) {
            if (pace_slots[i].surf == s) { slot = &pace_slots[i]; break; }
            if (!slot && pace_slots[i].surf == EGL_NO_SURFACE) slot = &pace_slots[i];
        }
        if (!slot) {
            slot = &pace_slots[pace_rr & 7];
            pace_rr++;
            slot->next_deadline = 0;
        }
        slot->surf = s;
        long long t1 = now_us();
        if (!slot->next_deadline || t1 - slot->next_deadline > clamp_us * 2) {
            slot->next_deadline = t1 + clamp_us;
        } else {
            long long rem = slot->next_deadline - t1;
            if (rem > 500) sleep_us(rem - 250);
            long long after = now_us();
            slot->next_deadline += clamp_us;
            if (slot->next_deadline < after) slot->next_deadline = after + clamp_us;
        }
    }
    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list) {
    typedef EGLContext (*fn_t)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglCreateContext");
    if (!fn) return EGL_NO_CONTEXT;
    // Mesa upgrades GLES 2.0 requests to GLES 3.x automatically; ANGLE strictly caps at 2.0 unless
    // major=3 is requested. Promote GLES 2.0 requests with automatic fallback to original attribs.
    EGLContext c = EGL_NO_CONTEXT;
    int want_es2 = 0, req_major = 1, has_webgl_flags = 0, n = 0;
    EGLint upgraded[34];
    if (attrib_list) {
        for (; n < 32 && attrib_list[n] != EGL_NONE; n += 2) {
            EGLint k = attrib_list[n];
            EGLint v = attrib_list[n + 1];
            upgraded[n] = k;
            upgraded[n + 1] = v;
            if (k == EGL_CONTEXT_CLIENT_VERSION) {
                req_major = v;
                if (req_major == 2) {
                    upgraded[n + 1] = 3;
                    want_es2 = 1;
                }
            } else if (k == EGL_CONTEXT_MINOR_VERSION && want_es2) {
                upgraded[n + 1] = 0;
            } else if (k == 0x31b3 || k == 0x31bd || k == 0x30fc || k == 0x33ac) {
                // Robustness / reset-notification / WebGL compatibility flags: keep isolated.
                has_webgl_flags = 1;
            }
        }
        upgraded[n] = EGL_NONE;
    }
    long tid = cur_tid();
    EGLConfig used_cfg = config;
    if (want_es2) {
        c = fn(dpy, config, share_context, upgraded);
    } else if (req_major >= 3 && !has_webgl_flags && share_context == EGL_NO_CONTEXT) {
        EGLContext peer_ctx = EGL_NO_CONTEXT;
        EGLConfig peer_cfg = NULL;
        pthread_mutex_lock(&g_share_mu);
        for (size_t i = 0; i < sizeof(g_shared_gles3) / sizeof(g_shared_gles3[0]); ++i) {
            if (g_shared_gles3[i].ctx != EGL_NO_CONTEXT && g_shared_gles3[i].tid == tid
                    && g_shared_gles3[i].dpy == dpy) {
                peer_ctx = g_shared_gles3[i].ctx;
                peer_cfg = g_shared_gles3[i].cfg;
                break;
            }
        }
        pthread_mutex_unlock(&g_share_mu);
        if (peer_ctx != EGL_NO_CONTEXT) {
            c = fn(dpy, config, peer_ctx, attrib_list);
            if (c == EGL_NO_CONTEXT && config == NULL && peer_cfg != NULL) {
                used_cfg = peer_cfg;
                c = fn(dpy, used_cfg, peer_ctx, attrib_list);
            }
            if (c == EGL_NO_CONTEXT) {
                used_cfg = config;
            }
        }
    }
    if (c == EGL_NO_CONTEXT) {
        c = fn(dpy, config, share_context, attrib_list);
    }
    if (c != EGL_NO_CONTEXT && !want_es2 && req_major >= 3 && !has_webgl_flags && share_context == EGL_NO_CONTEXT) {
        pthread_mutex_lock(&g_share_mu);
        int exists = 0;
        int free_idx = -1;
        for (size_t i = 0; i < sizeof(g_shared_gles3) / sizeof(g_shared_gles3[0]); ++i) {
            if (g_shared_gles3[i].ctx != EGL_NO_CONTEXT && g_shared_gles3[i].tid == tid
                    && g_shared_gles3[i].dpy == dpy) {
                exists = 1;
                break;
            }
            if (free_idx < 0 && g_shared_gles3[i].ctx == EGL_NO_CONTEXT) {
                free_idx = (int)i;
            }
        }
        if (!exists && free_idx >= 0) {
            g_shared_gles3[free_idx].tid = tid;
            g_shared_gles3[free_idx].dpy = dpy;
            g_shared_gles3[free_idx].ctx = c;
            g_shared_gles3[free_idx].cfg = used_cfg;
        }
        pthread_mutex_unlock(&g_share_mu);
    }
    return c;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    typedef EGLBoolean (*fn_t)(EGLDisplay, EGLContext);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglDestroyContext");
    if (ctx != EGL_NO_CONTEXT) {
        pthread_mutex_lock(&g_share_mu);
        for (size_t i = 0; i < sizeof(g_shared_gles3) / sizeof(g_shared_gles3[0]); ++i) {
            if (g_shared_gles3[i].ctx == ctx && g_shared_gles3[i].dpy == dpy) {
                g_shared_gles3[i].tid = 0;
                g_shared_gles3[i].dpy = EGL_NO_DISPLAY;
                g_shared_gles3[i].ctx = EGL_NO_CONTEXT;
                g_shared_gles3[i].cfg = NULL;
            }
        }
        pthread_mutex_unlock(&g_share_mu);
    }
    return fn ? fn(dpy, ctx) : EGL_FALSE;
}

const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    typedef const char *(*fn_t)(EGLDisplay, EGLint);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglQueryString");
    const char *s = fn ? fn(dpy, name) : NULL;
    if (s && dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS && strstr(s, "EGL_ANGLE_platform_angle")) {
        // Gecko treats EGL_ANGLE_platform_angle as Windows D3D11 ANGLE and takes D3D-only config paths.
        // Filter out ANGLE client extensions so Gecko uses the standard Linux Wayland GLES 3 path.
        static char filtered[2048];
        static int built = 0;
        pthread_mutex_lock(&g_init_mu);
        if (!built) {
            char *dst = filtered;
            size_t rem = sizeof(filtered) - 1;
            const char *p = s;
            while (*p) {
                while (*p == ' ') p++;
                const char *start = p;
                while (*p && *p != ' ') p++;
                size_t len = (size_t)(p - start);
                if (len == 0) break;
                if (len >= 10 && strncmp(start, "EGL_ANGLE_", 10) == 0) continue;
                if (len + 1 >= rem) break;
                if (dst != filtered) { *dst++ = ' '; rem--; }
                memcpy(dst, start, len);
                dst += len;
                rem -= len;
            }
            *dst = '\0';
            built = 1;
        }
        pthread_mutex_unlock(&g_init_mu);
        s = filtered;
    }
    return s;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname) {
    if (!procname) return NULL;
    if (strcmp(procname, "eglGetDisplay") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetDisplay;
    if (strcmp(procname, "eglGetPlatformDisplay") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay;
    if (strcmp(procname, "eglGetPlatformDisplayEXT") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplayEXT;
    if (strcmp(procname, "eglSwapInterval") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglSwapInterval;
    if (strcmp(procname, "eglSwapBuffers") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglSwapBuffers;
    if (strcmp(procname, "eglGetProcAddress") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetProcAddress;
    if (strcmp(procname, "eglCreateContext") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglCreateContext;
    if (strcmp(procname, "eglDestroyContext") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglDestroyContext;
    if (strcmp(procname, "eglQueryString") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglQueryString;
    angle_egl_handle();
    if (!g_real_gpa) return NULL;
    return g_real_gpa(procname);
}

// Forward all remaining standard EGL 1.5 and common KHR/EXT entrypoints to libangle-egl.so
// so both libEGL.so and libEGL.so.1 can symlink to libangle-wayland.so without SONAME cycles.
#define FWD(ret, name, params, args, fallback) \
ret name params { \
    typedef ret (*fn_t) params; \
    static fn_t fn = NULL; \
    if (!fn) fn = (fn_t)angle_sym(#name); \
    return fn ? fn args : (fallback); \
}

FWD(EGLBoolean, eglInitialize, (EGLDisplay dpy, EGLint *major, EGLint *minor), (dpy, major, minor), EGL_FALSE)
FWD(EGLBoolean, eglTerminate, (EGLDisplay dpy), (dpy), EGL_FALSE)
FWD(EGLint, eglGetError, (void), (), EGL_NOT_INITIALIZED)
FWD(EGLBoolean, eglGetConfigs, (EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config), (dpy, configs, config_size, num_config), EGL_FALSE)
FWD(EGLBoolean, eglChooseConfig, (EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config), (dpy, attrib_list, configs, config_size, num_config), EGL_FALSE)
FWD(EGLBoolean, eglGetConfigAttrib, (EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value), (dpy, config, attribute, value), EGL_FALSE)
FWD(EGLSurface, eglCreateWindowSurface, (EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list), (dpy, config, win, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePbufferSurface, (EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list), (dpy, config, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePixmapSurface, (EGLDisplay dpy, EGLConfig config, EGLNativePixmapType pixmap, const EGLint *attrib_list), (dpy, config, pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePbufferFromClientBuffer, (EGLDisplay dpy, EGLenum buftype, EGLClientBuffer buffer, EGLConfig config, const EGLint *attrib_list), (dpy, buftype, buffer, config, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformWindowSurface, (EGLDisplay dpy, EGLConfig config, void *native_window, const EGLAttrib *attrib_list), (dpy, config, native_window, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformWindowSurfaceEXT, (EGLDisplay dpy, EGLConfig config, void *native_window, const EGLint *attrib_list), (dpy, config, native_window, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformPixmapSurface, (EGLDisplay dpy, EGLConfig config, void *native_pixmap, const EGLAttrib *attrib_list), (dpy, config, native_pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformPixmapSurfaceEXT, (EGLDisplay dpy, EGLConfig config, void *native_pixmap, const EGLint *attrib_list), (dpy, config, native_pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLBoolean, eglDestroySurface, (EGLDisplay dpy, EGLSurface surface), (dpy, surface), EGL_FALSE)
FWD(EGLBoolean, eglQuerySurface, (EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value), (dpy, surface, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglSurfaceAttrib, (EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value), (dpy, surface, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglBindAPI, (EGLenum api), (api), EGL_FALSE)
FWD(EGLenum, eglQueryAPI, (void), (), EGL_NONE)
FWD(EGLBoolean, eglWaitClient, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglWaitGL, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglWaitNative, (EGLint engine), (engine), EGL_FALSE)
FWD(EGLBoolean, eglReleaseThread, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglBindTexImage, (EGLDisplay dpy, EGLSurface surface, EGLint buffer), (dpy, surface, buffer), EGL_FALSE)
FWD(EGLBoolean, eglReleaseTexImage, (EGLDisplay dpy, EGLSurface surface, EGLint buffer), (dpy, surface, buffer), EGL_FALSE)
FWD(EGLBoolean, eglCopyBuffers, (EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target), (dpy, surface, target), EGL_FALSE)
FWD(EGLBoolean, eglMakeCurrent, (EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx), (dpy, draw, read, ctx), EGL_FALSE)
FWD(EGLContext, eglGetCurrentContext, (void), (), EGL_NO_CONTEXT)
FWD(EGLSurface, eglGetCurrentSurface, (EGLint readdraw), (readdraw), EGL_NO_SURFACE)
FWD(EGLDisplay, eglGetCurrentDisplay, (void), (), EGL_NO_DISPLAY)
FWD(EGLBoolean, eglQueryContext, (EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value), (dpy, ctx, attribute, value), EGL_FALSE)
FWD(EGLSync, eglCreateSync, (EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list), (dpy, type, attrib_list), EGL_NO_SYNC)
FWD(EGLBoolean, eglDestroySync, (EGLDisplay dpy, EGLSync sync), (dpy, sync), EGL_FALSE)
FWD(EGLint, eglClientWaitSync, (EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout), (dpy, sync, flags, timeout), EGL_FALSE)
FWD(EGLBoolean, eglGetSyncAttrib, (EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib *value), (dpy, sync, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglWaitSync, (EGLDisplay dpy, EGLSync sync, EGLint flags), (dpy, sync, flags), EGL_FALSE)
FWD(EGLImage, eglCreateImage, (EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib *attrib_list), (dpy, ctx, target, buffer, attrib_list), EGL_NO_IMAGE)
FWD(EGLBoolean, eglDestroyImage, (EGLDisplay dpy, EGLImage image), (dpy, image), EGL_FALSE)
FWD(EGLImageKHR, eglCreateImageKHR, (EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list), (dpy, ctx, target, buffer, attrib_list), EGL_NO_IMAGE_KHR)
FWD(EGLBoolean, eglDestroyImageKHR, (EGLDisplay dpy, EGLImageKHR image), (dpy, image), EGL_FALSE)
FWD(EGLSyncKHR, eglCreateSyncKHR, (EGLDisplay dpy, EGLenum type, const EGLint *attrib_list), (dpy, type, attrib_list), EGL_NO_SYNC_KHR)
FWD(EGLBoolean, eglDestroySyncKHR, (EGLDisplay dpy, EGLSyncKHR sync), (dpy, sync), EGL_FALSE)
FWD(EGLint, eglClientWaitSyncKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout), (dpy, sync, flags, timeout), EGL_FALSE)
FWD(EGLBoolean, eglGetSyncAttribKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint attribute, EGLint *value), (dpy, sync, attribute, value), EGL_FALSE)
FWD(EGLint, eglWaitSyncKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags), (dpy, sync, flags), EGL_FALSE)
FWD(EGLBoolean, eglSwapBuffersWithDamageKHR, (EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects), EGL_FALSE)
FWD(EGLBoolean, eglSetDamageRegionKHR, (EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects), EGL_FALSE)
