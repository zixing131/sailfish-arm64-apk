/* Android EGL does not export the GBM dma-bufs used by the Linux D-Bus
 * frontend. Read the shared VirGL texture in QEMU's own EGL context, then
 * publish the result over the same Display1 Unix.Map path as the 2D console. */
static void android_flush(DBusDisplayListener *ddl)
{
    EGLContext old = eglGetCurrentContext();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface read = eglGetCurrentSurface(EGL_READ);
    unsigned width = ddl->android_width, height = ddl->android_height;
    GLuint fb;
    bool valid;

    if (!ddl->android_tex || !width || !height) {
        return;
    }
    if (!eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        qemu_egl_rn_ctx)) {
        error_report_once("SFOS_GL_ERROR: cannot bind scanout context");
        return;
    }
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           ddl->android_tex, 0);
    valid = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (valid) {
        glReadPixels(ddl->android_x, ddl->android_y, width, height, GL_RGBA,
                     GL_UNSIGNED_BYTE, ddl->android_rgba);
        valid = glGetError() == GL_NO_ERROR;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fb);
    if (!eglMakeCurrent(qemu_egl_display, draw, read, old) || !valid) {
        error_report_once("SFOS_GL_ERROR: framebuffer readback failed");
        return;
    }
    for (unsigned y = 0; y < height; y++) {
        const uint32_t *in = ddl->android_rgba + width *
                            (ddl->android_top ? y : height - 1 - y);
        uint32_t *dst = (uint32_t *)(surface_data(ddl->android_ds) +
                                    y * surface_stride(ddl->android_ds));
        for (unsigned x = 0; x < width; x++) {
            uint32_t p = in[x];
            dst[x] = (p & 0xff00ff00u) | ((p & 255) << 16) | ((p >> 16) & 255);
        }
    }
    if (ddl->ds != ddl->android_ds) {
        dbus_gfx_switch(&ddl->dcl, ddl->android_ds);
    }
    dbus_gfx_update(&ddl->dcl, 0, 0, width, height);
    if (!ddl->android_reported) {
        info_report("SFOS_VIRGL_SCANOUT=%ux%u", width, height);
        ddl->android_reported = true;
    }
}
