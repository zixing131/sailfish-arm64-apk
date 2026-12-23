// Qt 5.6 passes a wl_display to eglGetDisplay. ANGLE also needs the native window system.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

EGLDisplay eglGetDisplay(EGLNativeDisplayType display) {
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

EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    static _Thread_local PFNEGLSWAPBUFFERSPROC swap;
    static _Thread_local int reported;
    if (!swap) swap = (PFNEGLSWAPBUFFERSPROC)eglGetProcAddress("eglSwapBuffers");
    if (!swap || !swap(d, s)) return EGL_FALSE;
    if (!reported && getenv("SFOS_DEVICE_TESTS")) {
        const GLubyte *renderer = glGetString(GL_RENDERER);
        if (renderer) {
            fprintf(stderr, "SFOS_GPU_SWAP pid=%ld renderer=%s\n", (long)getpid(), renderer);
            reported = 1;
        }
    }
    return EGL_TRUE;
}
