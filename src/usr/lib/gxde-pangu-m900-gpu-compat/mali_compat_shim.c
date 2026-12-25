/*
 * mali_compat_shim.c — LD_PRELOAD compatibility shim for the Pangu M900
 * Mali-G52 (ARM Bifrost r35p0) vendor userspace.
 *
 * The vendor blob shipped by the UOS M900 image (libmali.so.0.23.0) is an
 * OpenGL ES only EGL 1.4 implementation built for a Debian 10 era userland.
 * GXDE 25 components need a few EGL/GBM/DRM behaviours that the blob does
 * not provide.  This shim fills those gaps:
 *
 *   drmGetRenderDeviceNameFromFd  GBM's Mali backend imports its ION/kbase
 *                                 dma-bufs into the DRM device with
 *                                 DRM_IOCTL_PRIME_FD_TO_HANDLE.  The
 *                                 huanglong DRM driver only allows this on
 *                                 the file that holds DRM master, so point
 *                                 the render-node lookup at /proc/self/fd/N
 *                                 (opening it dups the master file).
 *   eglGetPlatformDisplay         Qt5/Qt6 link the standard EGL 1.5 name
 *                                 directly; libmali only exports the EXT
 *                                 variant via eglGetProcAddress.
 *   eglCreatePlatformWindowSurface
 *                                 Qt5/Qt6's wayland-egl client buffer
 *                                 integration links this EGL 1.5 core
 *                                 symbol.  Without it the Qt Wayland EGL
 *                                 plugin fails to load and QtQuick/RHI apps
 *                                 abort.
 *   eglBindAPI / eglChooseConfig / eglCreateContext
 *                                 Several Qt6 components ask for desktop
 *                                 OpenGL (EGL_OPENGL_BIT), which libmali
 *                                 cannot provide.  Translate the request to
 *                                 OpenGL ES and the EGL 1.5 context
 *                                 attributes to the EGL 1.4 ES ones.
 *   gbm_bo_create_with_modifiers   Mali rejects {INVALID,LINEAR} ordering,
 *   gbm_bo_create_with_modifiers2  and {INVALID}-only lists.  Put LINEAR
 *                                 first / replace {INVALID} with {LINEAR}
 *                                 (except for Chromium's 1x1 dmabuf probe,
 *                                 which must be allowed to fail).
 *   gbm_bo_create                 Mali fails when GBM_BO_USE_LINEAR is set;
 *                                 retry without the hint.  This lets the
 *                                 compositor allocate a hardware cursor.
 *
 * Build:  gcc -O2 -shared -fPIC -o libmali_compat_shim.so mali_compat_shim.c -ldl
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SHIM_LOG(...)                                                                              \
    do {                                                                                           \
        if (getenv("MALI_SHIM_DEBUG"))                                                             \
            fprintf(stderr, "[mali-shim] " __VA_ARGS__);                                            \
    } while (0)

/* ================================================================== */
/* DRM: make Mali GBM use the compositor's DRM-master file             */
/* ================================================================== */

struct shim_drm_version {
    int major;
    int minor;
    int patchlevel;
    const char *name;
    int name_len;
};

static bool drm_driver_is_huanglong(int fd)
{
    static bool initialised;
    static void *drm_lib;
    static struct shim_drm_version *(*get_version)(int);
    static void (*free_version)(struct shim_drm_version *);

    if (!initialised) {
        initialised = true;
        drm_lib = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_NOLOAD);
        if (!drm_lib)
            drm_lib = dlopen("libdrm.so.2", RTLD_LAZY);
        if (drm_lib) {
            get_version = (struct shim_drm_version *(*)(int))dlsym(drm_lib, "drmGetVersion");
            free_version = (void (*)(struct shim_drm_version *))dlsym(drm_lib, "drmFreeVersion");
        }
    }
    if (!get_version)
        return false;

    struct shim_drm_version *v = get_version(fd);
    if (!v)
        return false;

    bool match = v->name && strcmp(v->name, "huanglong") == 0;
    if (free_version)
        free_version(v);
    return match;
}

/*
 * Opening /proc/self/fd/N is equivalent to dup(N): the returned descriptor
 * shares the same struct file (and therefore the same DRM file_priv, which
 * holds DRM master) as the fd passed in by the compositor.
 */
char *drmGetRenderDeviceNameFromFd(int fd)
{
    static char *(*real_fn)(int);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "drmGetRenderDeviceNameFromFd");

    if (drm_driver_is_huanglong(fd)) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        SHIM_LOG("drmGetRenderDeviceNameFromFd(%d) -> %s\n", fd, path);
        return strdup(path);
    }

    if (real_fn)
        return real_fn(fd);

    errno = ENOSYS;
    return NULL;
}

/* ================================================================== */
/* EGL                                                               */
/* ================================================================== */

typedef int EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef intptr_t EGLAttrib;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_NONE 0x3038
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_OPENGL_API 0x30A2
#define EGL_OPENGL_BIT 0x0008
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_CONTEXT_MAJOR_VERSION 0x30FB
#define EGL_CONTEXT_MINOR_VERSION 0x30FC
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY 0x31BD
#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#define EGL_PLATFORM_DEVICE_EXT 0x313F

/*
 * EGL 1.5 entry point missing from libmali.  Qt5/Qt6's wayland-egl client
 * buffer integration links it directly; forward to the EGL 1.4 window
 * surface entry point.  The attribute list used for Wayland surfaces is
 * empty (NULL or just EGL_NONE).
 */
EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display,
                                 const EGLAttrib *attrib_list)
{
    static EGLDisplay (*real_fn)(EGLenum, void *, const EGLAttrib *);

    if (!real_fn) {
        void *(*gpa)(const char *) = dlsym(RTLD_NEXT, "eglGetProcAddress");
        if (gpa)
            real_fn = (EGLDisplay (*)(EGLenum, void *, const EGLAttrib *))gpa("eglGetPlatformDisplayEXT");
    }
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }
    return real_fn(platform, native_display, attrib_list);
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
                                          void *native_window, const EGLAttrib *attrib_list)
{
    static EGLSurface (*real_fn)(EGLDisplay, EGLConfig, void *, const EGLint *);

    if (!real_fn) {
        real_fn = dlsym(RTLD_NEXT, "eglCreateWindowSurface");
        if (!real_fn) {
            void *(*gpa)(const char *) = dlsym(RTLD_NEXT, "eglGetProcAddress");
            if (gpa)
                real_fn = (EGLSurface (*)(EGLDisplay, EGLConfig, void *, const EGLint *))
                    gpa("eglCreateWindowSurface");
        }
    }
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }
    if (attrib_list && attrib_list[0] != EGL_NONE) {
        SHIM_LOG("eglCreatePlatformWindowSurface: unsupported attributes\n");
        return NULL;
    }
    return real_fn(dpy, config, native_window, NULL);
}

EGLBoolean eglBindAPI(EGLenum api)
{
    static EGLBoolean (*real_fn)(EGLenum);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglBindAPI");
    if (!real_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    if (api == EGL_OPENGL_API) {
        SHIM_LOG("eglBindAPI(EGL_OPENGL_API) -> EGL_OPENGL_ES_API\n");
        api = EGL_OPENGL_ES_API;
    }
    return real_fn(api);
}

/*
 * libmali only exposes OpenGL ES configs.  When a Qt component asks for a
 * desktop OpenGL config (EGL_OPENGL_BIT), rewrite the renderable type to
 * ES2; if the resulting request still has no match, relax stencil/depth.
 */
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    static EGLBoolean (*real_fn)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLint translated[128];
    EGLint relaxed[128];
    const EGLint *request = attrib_list;
    bool changed = false;

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglChooseConfig");
    if (!real_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }

    if (attrib_list) {
        int i = 0;
        for (; attrib_list[i] != EGL_NONE && i + 1 < 127; i += 2) {
            translated[i] = attrib_list[i];
            translated[i + 1] = attrib_list[i + 1];
            if (attrib_list[i] == EGL_RENDERABLE_TYPE &&
                (attrib_list[i + 1] & EGL_OPENGL_BIT)) {
                translated[i + 1] =
                    (attrib_list[i + 1] & ~EGL_OPENGL_BIT) | EGL_OPENGL_ES2_BIT;
                changed = true;
            }
        }
        translated[i] = EGL_NONE;
        request = translated;
    }

    EGLBoolean ok = real_fn(dpy, request, configs, config_size, num_config);

    if (changed && (!num_config || *num_config == 0) && request) {
        int j = 0;
        for (int i = 0; request[i] != EGL_NONE && i + 1 < 127; i += 2) {
            if (request[i] == 0x3026) /* EGL_STENCIL_SIZE */
                continue;
            if (request[i] == 0x3025) { /* EGL_DEPTH_SIZE */
                relaxed[j++] = 0x3025;
                relaxed[j++] = 16;
                continue;
            }
            relaxed[j++] = request[i];
            relaxed[j++] = request[i + 1];
        }
        relaxed[j] = EGL_NONE;
        ok = real_fn(dpy, relaxed, configs, config_size, num_config);
    }

    SHIM_LOG("eglChooseConfig(changed=%d) -> %d n=%d\n", changed, ok,
             num_config ? *num_config : -1);
    return ok;
}

/*
 * Translate EGL 1.5 core context attributes to the EGL 1.4 OpenGL ES ones
 * libmali understands.  Desktop GL / profile masks are dropped.
 */
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                            const EGLint *attrib_list)
{
    static EGLContext (*real_fn)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLint translated[160];
    int major = 0;
    int client_version = 0;
    int j = 0;
    bool changed = false;

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglCreateContext");
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }

    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE && i + 1 < 150; i += 2) {
            EGLint key = attrib_list[i];
            EGLint value = attrib_list[i + 1];
            switch (key) {
            case EGL_CONTEXT_MAJOR_VERSION:
                major = value;
                changed = true;
                continue;
            case EGL_CONTEXT_CLIENT_VERSION:
                client_version = value;
                changed = true;
                continue;
            case EGL_CONTEXT_MINOR_VERSION:
            case EGL_CONTEXT_OPENGL_PROFILE_MASK:
            case EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY:
                changed = true;
                continue;
            default:
                translated[j++] = key;
                translated[j++] = value;
                break;
            }
        }
    }

    int version = major > 0 ? major : (client_version > 0 ? client_version : 2);
    if (version > 3)
        version = 3;
    if (version < 1)
        version = 2;
    translated[j++] = EGL_CONTEXT_CLIENT_VERSION;
    translated[j++] = version;
    translated[j] = EGL_NONE;

    EGLContext ctx = real_fn(dpy, config, share_context, translated);
    if (!ctx && changed) {
        const EGLint fallback[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        SHIM_LOG("eglCreateContext: retrying with ES2\n");
        ctx = real_fn(dpy, config, share_context, fallback);
    }
    SHIM_LOG("eglCreateContext(version=%d, changed=%d) -> %p\n", version, changed, ctx);
    return ctx;
}

/* ================================================================== */
/* GBM                                                                */
/* ================================================================== */

struct gbm_device;
struct gbm_bo;
struct gbm_surface;

#define SHIM_DRM_FORMAT_MOD_LINEAR 0ULL
#define SHIM_DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#define SHIM_GBM_BO_USE_LINEAR (1u << 4)

static _Thread_local uint64_t fixed_modifiers[32];

struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *dev, uint32_t width,
                                            uint32_t height, uint32_t format,
                                            const uint64_t *modifiers, uint32_t count)
{
    static struct gbm_bo *(*real_fn)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                     const uint64_t *, uint32_t);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_bo_create_with_modifiers");
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }
    if (!modifiers || count == 0 || count > 32)
        return real_fn(dev, width, height, format, modifiers, count);

    bool has_linear = false;
    bool has_invalid = false;
    bool has_real_modifier = false;
    for (uint32_t i = 0; i < count; i++) {
        if (modifiers[i] == SHIM_DRM_FORMAT_MOD_LINEAR)
            has_linear = true;
        else if (modifiers[i] == SHIM_DRM_FORMAT_MOD_INVALID)
            has_invalid = true;
        else
            has_real_modifier = true;
    }

    if (has_real_modifier)
        return real_fn(dev, width, height, format, modifiers, count);

    if (has_invalid && !has_linear) {
        /* The 1x1 Chromium/Electron dmabuf probe must be allowed to fail:
         * turning it into a real linear BO makes gbm_bo_import(modifier=0)
         * fail forever and floods the log. */
        if (count == 1 && width == 1 && height == 1)
            return real_fn(dev, width, height, format, modifiers, count);
        fixed_modifiers[0] = SHIM_DRM_FORMAT_MOD_LINEAR;
        SHIM_LOG("gbm_bo_create_with_modifiers: {INVALID} -> {LINEAR} (%ux%u)\n", width,
                 height);
        return real_fn(dev, width, height, format, fixed_modifiers, 1);
    }

    if (has_invalid && has_linear) {
        fixed_modifiers[0] = SHIM_DRM_FORMAT_MOD_LINEAR;
        fixed_modifiers[1] = SHIM_DRM_FORMAT_MOD_INVALID;
        SHIM_LOG("gbm_bo_create_with_modifiers: reorder -> {LINEAR,INVALID}\n");
        return real_fn(dev, width, height, format, fixed_modifiers, 2);
    }

    return real_fn(dev, width, height, format, modifiers, count);
}

struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *dev, uint32_t width,
                                             uint32_t height, uint32_t format,
                                             uint32_t flags, const uint64_t *modifiers,
                                             uint32_t count)
{
    (void)flags;
    return gbm_bo_create_with_modifiers(dev, width, height, format, modifiers, count);
}

struct gbm_surface *gbm_surface_create_with_modifiers2(struct gbm_device *dev, uint32_t width,
                                                       uint32_t height, uint32_t format,
                                                       const uint64_t *modifiers, uint32_t count,
                                                       uint32_t flags)
{
    static struct gbm_surface *(*with_mods)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                            const uint64_t *, uint32_t);
    static struct gbm_surface *(*plain)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                       uint32_t);
    (void)flags;

    if (!with_mods) {
        with_mods = dlsym(RTLD_NEXT, "gbm_surface_create_with_modifiers");
        plain = dlsym(RTLD_NEXT, "gbm_surface_create");
    }
    if (with_mods)
        return with_mods(dev, width, height, format, modifiers, count);
    if (plain)
        return plain(dev, width, height, format, 1u /* GBM_BO_USE_SCANOUT */);
    errno = ENOSYS;
    return NULL;
}

struct gbm_bo *gbm_bo_create(struct gbm_device *dev, uint32_t width, uint32_t height,
                             uint32_t format, uint32_t usage)
{
    static struct gbm_bo *(*real_fn)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                     uint32_t);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_bo_create");
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }

    struct gbm_bo *bo = real_fn(dev, width, height, format, usage);
    if (!bo && (usage & SHIM_GBM_BO_USE_LINEAR)) {
        SHIM_LOG("gbm_bo_create: retry without GBM_BO_USE_LINEAR\n");
        bo = real_fn(dev, width, height, format, usage & ~SHIM_GBM_BO_USE_LINEAR);
    }
    return bo;
}
