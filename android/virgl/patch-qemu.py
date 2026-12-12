"""Apply the Android-only backend to Termux's pinned QEMU 11.1.4 tree."""
from pathlib import Path


def replace(file, old, new):
    path = Path(file)
    src = path.read_text(encoding='utf-8')
    if src.count(old) != 1:
        raise ValueError(f'unsupported QEMU source: {file}: {old!r}')
    path.write_text(src.replace(old, new), encoding='utf-8')


replace('meson.build', "gbm = dependency('gbm', method: 'pkg-config', required: false)", 'gbm = not_found')
egl = 'ui/egl-helpers.c'
replace(egl, '#if defined(CONFIG_X11) || defined(CONFIG_GBM) || defined(WIN32)', '#if defined(__ANDROID__) || defined(CONFIG_X11) || defined(CONFIG_GBM) || defined(WIN32)')
replace(egl, 'EGL_CONTEXT_CLIENT_VERSION, 2,', 'EGL_CONTEXT_CLIENT_VERSION, 3,')
replace(egl, '''#ifdef WIN32
    if (qemu_egl_init_dpy_win32(EGL_DEFAULT_DISPLAY, mode) < 0)''', '''#ifdef __ANDROID__
    if (qemu_egl_init_dpy(EGL_DEFAULT_DISPLAY, 0, DISPLAY_GL_MODE_ES) < 0 ||
        !(qemu_egl_rn_ctx = qemu_egl_init_ctx())) {
        error_setg(errp, "SFOS_GL_ERROR: Android EGL initialization failed");
        return false;
    }
    info_report("SFOS_HOST_GL=%s (%s)", glGetString(GL_RENDERER), glGetString(GL_VERSION));
#elif defined(WIN32)
    if (qemu_egl_init_dpy_win32(EGL_DEFAULT_DISPLAY, mode) < 0)''')
replace('hw/display/virtio-gpu-virgl.c', 'ret = virgl_renderer_init(g, flags,', 'ret = virgl_renderer_init(g, flags | VIRGL_RENDERER_USE_GLES,')

# CPU surfaces are already handled by Display1. Skip desktop-only GL shaders.
for op, args in [('create', ''), ('destroy', ''), ('update', ', x, y, w, h')]:
    replace('ui/dbus.c', f'surface_gl_{op}_texture(ctx->gls, surface{args});', 'return;')
replace('ui/dbus.c', 'dd->glctx.gls = qemu_gl_init_shader();', 'dd->glctx.gls = NULL;')
listener = 'ui/dbus-listener.c'
replace(listener, '    bool can_share_map;', '''    bool can_share_map;
    DisplaySurface *android_ds;
    uint32_t *android_rgba;
    uint32_t android_width, android_height, android_x, android_y, android_tex;
    bool android_top, android_reported;''')
replace(listener, 'static void dbus_scanout_texture(', Path(__file__).with_name('readback.c').read_text() + '\nstatic void dbus_scanout_texture(')
replace(listener, '    trace_dbus_scanout_texture(tex_id, backing_y_0_top,', '''    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    ddl->android_tex = 0;
    if (!tex_id || !w || !h || w > 4096 || h > 4096 || w * h > 8388608 ||
        backing_width < w || backing_height < h || x > backing_width - w || y > backing_height - h) {
        return;
    }
    if (w != ddl->android_width || h != ddl->android_height) {
        if (ddl->ds == ddl->android_ds) {
            dbus_gfx_switch(dcl, NULL);
        }
        g_clear_pointer(&ddl->android_ds, qemu_free_displaysurface);
        ddl->android_ds = qemu_create_displaysurface(w, h);
        ddl->android_rgba = g_renew(uint32_t, ddl->android_rgba, w * h);
        ddl->android_width = w;
        ddl->android_height = h;
    }
    ddl->android_tex = tex_id;
    ddl->android_top = backing_y_0_top;
    ddl->android_x = x;
    ddl->android_y = backing_y_0_top ? y : backing_height - y - h;
    trace_dbus_scanout_texture(tex_id, backing_y_0_top,''')
replace(listener, '    dbus_call_update_gl(dcl, x, y, w, h);', '    android_flush(container_of(dcl, DBusDisplayListener, dcl));')
replace(listener, '    qemu_dbus_display1_listener_call_disable(', '    ddl->android_tex = 0;\n    qemu_dbus_display1_listener_call_disable(')
replace(listener, '    qemu_console_unregister_listener(&ddl->dcl);', '''    qemu_console_unregister_listener(&ddl->dcl);
    g_clear_pointer(&ddl->android_ds, qemu_free_displaysurface);
    g_clear_pointer(&ddl->android_rgba, g_free);''')
# No GBM or DMA-BUF export: route ordinary 2D switch/update through Unix.Map.
for function, body in [('dbus_gl_gfx_switch', 'dbus_gfx_switch(dcl, new_surface);'),
                       ('dbus_gl_gfx_update', 'dbus_gfx_update(dcl, x, y, w, h);')]:
    src = Path(listener).read_text(encoding='utf-8')
    start = src.index('static void ' + function + '(')
    end = src.index('\n}', start)
    replace(listener, src[start:end], src[start:src.index('{', start) + 1] + '\n    ' + body)
