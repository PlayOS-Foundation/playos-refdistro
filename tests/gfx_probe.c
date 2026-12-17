/*
 * playos-refdistro/tests/gfx_probe.c — Sprint 55 graphics capability probe
 *
 * Test-only diagnostic (never installed in the image). Run on the ROG Ally as
 * root for diagnostics and through the game manifest launch path (uid 1001,
 * Landlock + seccomp) for the sandbox acceptance check.
 *
 * Verifies:
 *   - EGL GLES 3.2 context (explicit major 3/minor 2) and GL_VERSION
 *   - EGL desktop OpenGL 4.6 core context via EGL_OPENGL_API and GL_VERSION
 *   - Vulkan loader/device with apiVersion >= 1.3, wayland surface instance
 *     extensions and a graphics queue with VK_KHR_swapchain
 *
 * EGL display selection prefers EGL_MESA_platform_surfaceless (no window/X11),
 * falls back to wayland-client + EGL_PLATFORM_WAYLAND_KHR when available.
 *
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wayland-client.h>
#include <vulkan/vulkan.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x0040
#endif
#ifndef EGL_OPENGL_BIT
#define EGL_OPENGL_BIT 0x0008
#endif
#ifndef EGL_CONTEXT_MAJOR_VERSION
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#endif
#ifndef EGL_CONTEXT_MINOR_VERSION
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#endif
#ifndef EGL_CONTEXT_OPENGL_PROFILE_MASK
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#endif
#ifndef EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT 0x00000001
#endif
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif

typedef const unsigned char *(*gl_get_string_fn)(unsigned int name);
#define PROBE_GL_VERSION  0x1F02
#define PROBE_GL_RENDERER 0x1F01

static int parse_version(const char *s, int *major, int *minor)
{
    const char *p = s;
    int a = 0, b = 0;

    if (!p || !*p)
        return 0;
    while (*p && (*p < '0' || *p > '9'))
        p++;
    if (!*p)
        return 0;
    while (*p >= '0' && *p <= '9') {
        a = a * 10 + (*p - '0');
        p++;
    }
    if (*p != '.')
        return 0;
    p++;
    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        b = b * 10 + (*p - '0');
        p++;
    }
    *major = a;
    *minor = b;
    return 1;
}

static void report_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("GFX_PROBE: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

struct display_state {
    EGLDisplay display;
    struct wl_display *wl;
};

static EGLDisplay get_platform_display(EGLenum platform, void *native_display)
{
#if defined(EGL_VERSION_1_5)
    EGLDisplay d = eglGetPlatformDisplay(platform, native_display, NULL);
    if (d != EGL_NO_DISPLAY)
        return d;
#endif
    {
        PFNEGLGETPLATFORMDISPLAYEXTPROC fn =
            (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (fn)
            return fn(platform, (void *)native_display, NULL);
    }
    return EGL_NO_DISPLAY;
}

static EGLDisplay open_display(struct display_state *st)
{
    memset(st, 0, sizeof(*st));

    /* Prefer Mesa surfaceless platform: no window, no X11, no Wayland. */
    {
        EGLDisplay d = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA,
                                            EGL_DEFAULT_DISPLAY);
        if (d != EGL_NO_DISPLAY) {
            st->display = d;
            return d;
        }
    }

    /* Fallback: a live Wayland connection when a display is available. */
    if (getenv("WAYLAND_DISPLAY")) {
        struct wl_display *wl = wl_display_connect(NULL);
        if (wl) {
            EGLDisplay d = get_platform_display(EGL_PLATFORM_WAYLAND_KHR, wl);
            if (d != EGL_NO_DISPLAY) {
                st->display = d;
                st->wl = wl;
                return d;
            }
            wl_display_disconnect(wl);
        }
    }

    /* Last resort: EGL default display (may work on Mesa/glvnd). */
    {
        EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (d != EGL_NO_DISPLAY) {
            st->display = d;
            return d;
        }
    }
    return EGL_NO_DISPLAY;
}

static int choose_config(EGLDisplay dpy, EGLint renderable_type, EGLConfig *out)
{
    EGLint attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, renderable_type,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLint attrs_any[] = {
        EGL_RENDERABLE_TYPE, renderable_type,
        EGL_NONE
    };
    EGLint n = 0;

    if (eglChooseConfig(dpy, attrs, out, 1, &n) && n > 0)
        return 1;
    n = 0;
    if (eglChooseConfig(dpy, attrs_any, out, 1, &n) && n > 0)
        return 1;
    return 0;
}

static EGLSurface bind_context(EGLDisplay dpy, EGLConfig cfg, EGLContext ctx)
{
    EGLint pb_attrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attrs);
    const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);

    if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx))
        return surf;
    if (surf != EGL_NO_SURFACE) {
        eglDestroySurface(dpy, surf);
        surf = EGL_NO_SURFACE;
    }
    if (exts && strstr(exts, "EGL_KHR_surfaceless_context") &&
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
        return EGL_NO_SURFACE; /* no pbuffer needed; distinguish below */
    return (EGLSurface)0x1; /* sentinel: failed */
}

static int check_gles(EGLDisplay dpy)
{
    EGLConfig cfg = NULL;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf;
    EGLint attrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 2,
        EGL_NONE
    };
    gl_get_string_fn get_string;
    const char *version = NULL;
    const char *renderer = NULL;
    int major = 0, minor = 0;

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        report_line("gles=FAIL bind_api error=0x%x", eglGetError());
        return -1;
    }
    if (!choose_config(dpy, EGL_OPENGL_ES3_BIT, &cfg)) {
        report_line("gles=FAIL no_config error=0x%x", eglGetError());
        return -1;
    }
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    if (ctx == EGL_NO_CONTEXT) {
        report_line("gles=FAIL create_context error=0x%x", eglGetError());
        return -1;
    }
    surf = bind_context(dpy, cfg, ctx);
    if (surf == (EGLSurface)0x1) {
        report_line("gles=FAIL make_current error=0x%x", eglGetError());
        eglDestroyContext(dpy, ctx);
        return -1;
    }

    get_string = (gl_get_string_fn)eglGetProcAddress("glGetString");
    if (!get_string) {
        report_line("gles=FAIL glGetString_unavailable");
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE)
            eglDestroySurface(dpy, surf);
        eglDestroyContext(dpy, ctx);
        return -1;
    }
    {
        const unsigned char *v = get_string(PROBE_GL_VERSION);
        const unsigned char *r = get_string(PROBE_GL_RENDERER);
        if (v)
            version = (const char *)v;
        if (r)
            renderer = (const char *)r;
    }

    if (!parse_version(version, &major, &minor) ||
        major < 3 || (major == 3 && minor < 2)) {
        report_line("gles=FAIL version=\"%s\" need>=3.2", version ? version : "(null)");
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE)
            eglDestroySurface(dpy, surf);
        eglDestroyContext(dpy, ctx);
        return -1;
    }

    report_line("gles=%d.%d renderer=\"%s\" version=\"%s\"",
                major, minor, renderer ? renderer : "?", version ? version : "?");
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE)
        eglDestroySurface(dpy, surf);
    eglDestroyContext(dpy, ctx);
    return 0;
}

static int check_desktop_gl(EGLDisplay dpy)
{
    EGLConfig cfg = NULL;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf;
    EGLint attrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 6,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
    gl_get_string_fn get_string;
    const char *version = NULL;
    const char *renderer = NULL;
    int major = 0, minor = 0;

    if (!eglBindAPI(EGL_OPENGL_API)) {
        report_line("gl=FAIL bind_api error=0x%x", eglGetError());
        return -1;
    }
    if (!choose_config(dpy, EGL_OPENGL_BIT, &cfg)) {
        report_line("gl=FAIL no_config error=0x%x", eglGetError());
        return -1;
    }
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    if (ctx == EGL_NO_CONTEXT) {
        report_line("gl=FAIL create_context error=0x%x", eglGetError());
        return -1;
    }
    surf = bind_context(dpy, cfg, ctx);
    if (surf == (EGLSurface)0x1) {
        report_line("gl=FAIL make_current error=0x%x", eglGetError());
        eglDestroyContext(dpy, ctx);
        return -1;
    }

    get_string = (gl_get_string_fn)eglGetProcAddress("glGetString");
    if (!get_string) {
        report_line("gl=FAIL glGetString_unavailable");
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE)
            eglDestroySurface(dpy, surf);
        eglDestroyContext(dpy, ctx);
        return -1;
    }
    {
        const unsigned char *v = get_string(PROBE_GL_VERSION);
        const unsigned char *r = get_string(PROBE_GL_RENDERER);
        if (v)
            version = (const char *)v;
        if (r)
            renderer = (const char *)r;
    }

    if (!parse_version(version, &major, &minor) || major < 4 ||
        (major == 4 && minor < 6)) {
        report_line("gl=FAIL version=\"%s\" need>=4.6", version ? version : "(null)");
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE)
            eglDestroySurface(dpy, surf);
        eglDestroyContext(dpy, ctx);
        return -1;
    }

    report_line("gl=%d.%d renderer=\"%s\" version=\"%s\"",
                major, minor, renderer ? renderer : "?", version ? version : "?");
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE)
        eglDestroySurface(dpy, surf);
    eglDestroyContext(dpy, ctx);
    return 0;
}

static int check_vulkan(void)
{
    uint32_t loader_version = VK_API_VERSION_1_0;
    uint32_t ext_count = 0;
    VkExtensionProperties *exts = NULL;
    int have_surface = 0, have_wayland = 0;
    const char *enable_exts[2] = { "VK_KHR_surface", "VK_KHR_wayland_surface" };
    VkApplicationInfo app;
    VkInstanceCreateInfo ici;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult res;
    uint32_t dev_count = 0;
    VkPhysicalDevice *devs = NULL;
    int ok = -1;
    uint32_t i;

    (void)vkEnumerateInstanceVersion(&loader_version);
    res = vkEnumerateInstanceExtensionProperties(NULL, &ext_count, NULL);
    if (res != VK_SUCCESS) {
        report_line("vulkan=FAIL enumerate_instance_extensions rc=%d", (int)res);
        return -1;
    }
    if (ext_count > 0) {
        exts = calloc(ext_count, sizeof(*exts));
        if (!exts) {
            report_line("vulkan=FAIL oom");
            return -1;
        }
        if (vkEnumerateInstanceExtensionProperties(NULL, &ext_count, exts) != VK_SUCCESS) {
            free(exts);
            report_line("vulkan=FAIL enumerate_instance_extensions_2");
            return -1;
        }
        for (i = 0; i < ext_count; i++) {
            if (strcmp(exts[i].extensionName, "VK_KHR_surface") == 0)
                have_surface = 1;
            if (strcmp(exts[i].extensionName, "VK_KHR_wayland_surface") == 0)
                have_wayland = 1;
        }
        free(exts);
    }
    if (!have_surface || !have_wayland) {
        report_line("vulkan=FAIL missing_instance_extensions surface=%d wayland_surface=%d",
                    have_surface, have_wayland);
        return -1;
    }

    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "playos-gfx-probe";
    app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app.pEngineName = "playos";
    app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = enable_exts;

    res = vkCreateInstance(&ici, NULL, &instance);
    if (res != VK_SUCCESS) {
        report_line("vulkan=FAIL create_instance rc=%d", (int)res);
        return -1;
    }

    res = vkEnumeratePhysicalDevices(instance, &dev_count, NULL);
    if (res != VK_SUCCESS || dev_count == 0) {
        report_line("vulkan=FAIL no_devices rc=%d count=%u", (int)res, dev_count);
        vkDestroyInstance(instance, NULL);
        return -1;
    }
    devs = calloc(dev_count, sizeof(*devs));
    if (!devs) {
        report_line("vulkan=FAIL oom");
        vkDestroyInstance(instance, NULL);
        return -1;
    }
    if (vkEnumeratePhysicalDevices(instance, &dev_count, devs) != VK_SUCCESS) {
        report_line("vulkan=FAIL enumerate_devices");
        free(devs);
        vkDestroyInstance(instance, NULL);
        return -1;
    }

    for (i = 0; i < dev_count; i++) {
        VkPhysicalDeviceProperties props;
        uint32_t dext_count = 0;
        VkExtensionProperties *dexts = NULL;
        int have_swapchain = 0;
        uint32_t qcount = 0;
        VkQueueFamilyProperties *qprops = NULL;
        int have_gfx = 0;
        uint32_t j;

        memset(&props, 0, sizeof(props));
        vkGetPhysicalDeviceProperties(devs[i], &props);

        dext_count = 0;
        if (vkEnumerateDeviceExtensionProperties(devs[i], NULL, &dext_count, NULL) == VK_SUCCESS &&
            dext_count > 0) {
            dexts = calloc(dext_count, sizeof(*dexts));
            if (dexts &&
                vkEnumerateDeviceExtensionProperties(devs[i], NULL, &dext_count, dexts) == VK_SUCCESS) {
                for (j = 0; j < dext_count; j++)
                    if (strcmp(dexts[j].extensionName, "VK_KHR_swapchain") == 0)
                        have_swapchain = 1;
            }
            free(dexts);
        }

        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, NULL);
        if (qcount > 0) {
            qprops = calloc(qcount, sizeof(*qprops));
            if (qprops) {
                vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcount, qprops);
                for (j = 0; j < qcount; j++)
                    if (qprops[j].queueFlags & VK_QUEUE_GRAPHICS_BIT)
                        have_gfx = 1;
                free(qprops);
            }
        }

        if (props.apiVersion >= VK_API_VERSION_1_3 && have_swapchain && have_gfx) {
            report_line("vulkan=%u.%u.%u device=\"%s\" loader=%u.%u.%u swapchain=1",
                        VK_VERSION_MAJOR(props.apiVersion),
                        VK_VERSION_MINOR(props.apiVersion),
                        VK_VERSION_PATCH(props.apiVersion),
                        props.deviceName,
                        VK_VERSION_MAJOR(loader_version),
                        VK_VERSION_MINOR(loader_version),
                        VK_VERSION_PATCH(loader_version));
            ok = 0;
            break;
        }
        if (i + 1 == dev_count) {
            report_line("vulkan=FAIL device=\"%s\" api=%u.%u.%u swapchain=%d graphics_queue=%d",
                        props.deviceName,
                        VK_VERSION_MAJOR(props.apiVersion),
                        VK_VERSION_MINOR(props.apiVersion),
                        VK_VERSION_PATCH(props.apiVersion),
                        have_swapchain, have_gfx);
        }
    }

    free(devs);
    vkDestroyInstance(instance, NULL);
    return ok;
}

int main(void)
{
    struct display_state dst;
    EGLDisplay dpy;
    EGLint egl_major = 0, egl_minor = 0;
    int fail = 0;

    dpy = open_display(&dst);
    if (dpy == EGL_NO_DISPLAY) {
        report_line("egl=FAIL no_display");
        fail = 1;
    } else if (!eglInitialize(dpy, &egl_major, &egl_minor)) {
        report_line("egl=FAIL initialize error=0x%x", eglGetError());
        fail = 1;
    } else {
        report_line("egl=%d.%d initialized", egl_major, egl_minor);
        if (check_gles(dpy) != 0)
            fail = 1;
        if (check_desktop_gl(dpy) != 0)
            fail = 1;
        eglTerminate(dpy);
    }
    if (dst.wl)
        wl_display_disconnect(dst.wl);

    if (check_vulkan() != 0)
        fail = 1;

    if (fail == 0) {
        report_line("PASS");
        return 0;
    }
    report_line("FAIL");
    return 1;
}
