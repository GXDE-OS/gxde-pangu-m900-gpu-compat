/*
 * mali_compat_shim.c — LD_PRELOAD compatibility shim for the Pangu M900
 * Mali-G52 (ARM Bifrost r35p0) vendor userspace.
 *
 * The vendor blob shipped by the UOS M900 image (libmali.so.0.23.0) is an
 * OpenGL ES only EGL 1.4 implementation built for a Debian 10 era userland.
 * GXDE 25 components need a few EGL/GBM/DRM behaviours that the blob does
 * not provide.  This shim fills those gaps:
 *
 *   DRM:
 *   drmGetRenderDeviceNameFromFd  GBM's Mali backend imports its ION/kbase
 *                                 dma-bufs into the DRM device with
 *                                 DRM_IOCTL_PRIME_FD_TO_HANDLE.  The
 *                                 huanglong DRM driver only allows this on
 *                                 the file that holds DRM master, so point
 *                                 the render-node lookup at /proc/self/fd/N
 *                                 (opening it dups the master file).
 *
 *   GBM (Mesa 17/21+ helpers missing from the old vendor gbm):
 *   gbm_bo_create_with_modifiers   Mali rejects {INVALID,LINEAR} ordering,
 *   gbm_bo_create_with_modifiers2  and {INVALID}-only lists.  Put LINEAR
 *                                  first / replace {INVALID} with {LINEAR}
 *                                  (except for Chromium's 1x1 dmabuf probe,
 *                                  which must be allowed to fail).
 *                                  _with_modifiers2 uses the correct Mesa
 *                                  ABI (flags is the LAST argument).
 *   gbm_bo_create                 Mali fails when GBM_BO_USE_LINEAR is set;
 *                                 retry without the hint.
 *   gbm_bo_get_fd_for_plane       single-plane forwarding for Xwayland/glamor.
 *   gbm_bo_get_bpp                Mesa lookup table (Xtigervnc).
 *   gbm_format_get_name           pure fourcc formatting (debug/logging).
 *   gbm_device_get_format_modifier_plane_count
 *                                 xdg-desktop-portal ScreenCast needs it at
 *                                 link time; single-plane Mali returns 1.
 *
 *   EGL (EGL 1.4 blob -> 1.5 core names):
 *   eglGetPlatformDisplay / eglCreatePlatformWindowSurface /
 *   eglCreatePlatformPixmapSurface
 *                                 Qt5/Qt6 link the EGL 1.5 core symbols;
 *                                 EGLAttrib (64-bit) pairs are converted to
 *                                 EGLint (32-bit) pairs for the EXT entry.
 *   eglCreateImage / eglDestroyImage
 *   eglCreateSync / eglDestroySync / eglClientWaitSync / eglWaitSync /
 *   eglGetSyncAttrib               EGL 1.5 core names, forwarded to the KHR
 *                                 entry points via eglGetProcAddress.
 *   eglGetProcAddress              hands out the shims above to clients that
 *                                 resolve EGL 1.5 entry points via GPA.
 *   eglBindAPI / eglChooseConfig / eglCreateContext
 *                                 desktop-GL -> ES2 fallback and EGL 1.5
 *                                 context attribute translation; explicit
 *                                 desktop-GL profile requests are refused
 *                                 rather than faked with a GLES context.
 *   X11/XCB display rejection      only when the real EGL provider is libmali:
 *                                 an X11 Display* must fail cleanly so the
 *                                 app falls back to Mesa/GLX.
 *
 * Debug: set MALI_SHIM_DEBUG=1 to trace every fallback/rewrite (silent by
 * default). Logs are prefixed with "[mali-shim]".
 *
 * Build: gcc -O2 -shared -fPIC -o libmali_compat_shim.so mali_compat_shim.c -ldl
 * (see the top-level Makefile; no -dev headers are required).
 *
 * Portions of the EGL compatibility logic (provider detection, EGLAttrib ->
 * EGLint conversion, X11/XCB display detection, ES context retry) are
 * adapted from gxde-hisi-9000c-gpu-compat 1.1.0, which in turn adapted them
 * from https://github.com/meanlint/maleoon910-wayland-compat (MIT License).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Debug logging                                                      */
/*                                                                    */
/* Keep it silent by default: the shim is preloaded into every GUI    */
/* process, and the per-buffer allocate path would flood stderr.      */
/* ------------------------------------------------------------------ */
static int shim_debug_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
        enabled = getenv("MALI_SHIM_DEBUG") != NULL;
    return enabled;
}

#define SHIM_LOG(...)                                                      \
    do {                                                                   \
        if (shim_debug_enabled()) {                                        \
            fprintf(stderr, "[mali-shim] " __VA_ARGS__);                   \
        }                                                                  \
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
/* GBM                                                                */
/* ================================================================== */

struct gbm_device;
struct gbm_bo;
struct gbm_surface;
struct gbm_format_name_desc {
    char name[5];
};

typedef int EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef intptr_t EGLAttrib;
typedef uint64_t EGLTime;
typedef void *EGLNativeDisplayType;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLSync;
typedef void *EGLImage;
typedef void *EGLClientBuffer;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_NONE 0x3038
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_OPENGL_API 0x30A2
#define EGL_OPENGL_BIT 0x0008
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_SURFACE_TYPE 0x3033
#define EGL_WINDOW_BIT 0x0004
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_CONTEXT_MAJOR_VERSION 0x30FB
#define EGL_CONTEXT_MINOR_VERSION 0x30FC
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY 0x31BD
#define EGL_PLATFORM_X11_KHR 0x31D2
#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#define EGL_PLATFORM_XCB_EXT 0x31DC
#define EGL_PLATFORM_DEVICE_EXT 0x313F

#define SHIM_DRM_FORMAT_MOD_LINEAR 0ULL
#define SHIM_DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#define SHIM_GBM_BO_USE_LINEAR (1u << 4)
#define SHIM_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
     ((uint32_t)(d) << 24))

static _Thread_local uint64_t fixed_modifiers[32];

static const uint64_t *mali_fixup_modifier_list(const uint64_t *modifiers,
                                                uint32_t count, uint32_t width,
                                                uint32_t height, uint32_t format,
                                                uint32_t *out_count)
{
    bool has_linear = false;
    bool has_invalid = false;
    bool has_real_modifier = false;

    *out_count = count;
    if (!modifiers || count == 0 || count > 32)
        return modifiers;

    for (uint32_t i = 0; i < count; i++) {
        if (modifiers[i] == SHIM_DRM_FORMAT_MOD_LINEAR)
            has_linear = true;
        else if (modifiers[i] == SHIM_DRM_FORMAT_MOD_INVALID)
            has_invalid = true;
        else
            has_real_modifier = true;
    }

    if (has_real_modifier)
        return modifiers;

    if (has_invalid && !has_linear) {
        /* The 1x1 Chromium/Electron dmabuf probe must be allowed to fail:
         * turning it into a real linear BO makes gbm_bo_import(modifier=0)
         * fail forever and floods the log. */
        if (count == 1 && width == 1 && height == 1)
            return modifiers;
        fixed_modifiers[0] = SHIM_DRM_FORMAT_MOD_LINEAR;
        *out_count = 1;
        SHIM_LOG("modifier list {INVALID} -> {LINEAR} (%ux%u fmt=0x%08x)\n",
                 width, height, format);
        return fixed_modifiers;
    }

    if (has_invalid && has_linear) {
        fixed_modifiers[0] = SHIM_DRM_FORMAT_MOD_LINEAR;
        fixed_modifiers[1] = SHIM_DRM_FORMAT_MOD_INVALID;
        *out_count = 2;
        SHIM_LOG("modifier list reorder -> {LINEAR,INVALID} (%ux%u)\n",
                 width, height);
        return fixed_modifiers;
    }

    return modifiers;
}

struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *dev, uint32_t width,
                                            uint32_t height, uint32_t format,
                                            const uint64_t *modifiers, uint32_t count)
{
    static struct gbm_bo *(*real_fn)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                     const uint64_t *, uint32_t);
    static struct gbm_bo *(*plain_fn)(struct gbm_device *, uint32_t, uint32_t, uint32_t,
                                      uint32_t);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_bo_create_with_modifiers");
    if (!real_fn) {
        if (!plain_fn)
            plain_fn = dlsym(RTLD_NEXT, "gbm_bo_create");
        SHIM_LOG("gbm_bo_create_with_modifiers(%ux%u fmt=0x%08x): no "
                 "modifier entry -> gbm_bo_create\n", width, height, format);
        return plain_fn ? plain_fn(dev, width, height, format, 0) : NULL;
    }
    if (!modifiers || count == 0 || count > 32)
        return real_fn(dev, width, height, format, modifiers, count);

    uint32_t fixed_count = 0;
    const uint64_t *fixed = mali_fixup_modifier_list(modifiers, count,
                                                     width, height, format,
                                                     &fixed_count);
    SHIM_LOG("gbm_bo_create_with_modifiers(%ux%u fmt=0x%08x): %u -> %u "
             "modifiers\n", width, height, format, count, fixed_count);
    return real_fn(dev, width, height, format, fixed, fixed_count);
}

/*
 * Mesa 21+ ABI: flags is the LAST argument (see <gbm.h>).  The pre-1.1.0
 * hisi shim had flags before modifiers, which made every direct caller of
 * gbm_bo_create_with_modifiers2 misinterpret count as a pointer.  Keep the
 * correct signature here so the compiler and selftest catch regressions.
 */
struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *dev,
                                             uint32_t width, uint32_t height,
                                             uint32_t format,
                                             const uint64_t *modifiers,
                                             unsigned int count, uint32_t flags)
{
    static struct gbm_bo *(*real2)(struct gbm_device *, uint32_t, uint32_t,
                                   uint32_t, const uint64_t *, unsigned int,
                                   uint32_t);
    static struct gbm_bo *(*plain_fn)(struct gbm_device *, uint32_t, uint32_t,
                                      uint32_t, uint32_t);

    if (!real2)
        real2 = dlsym(RTLD_NEXT, "gbm_bo_create_with_modifiers2");
    if (!plain_fn)
        plain_fn = dlsym(RTLD_NEXT, "gbm_bo_create");

    if (!modifiers || count == 0) {
        SHIM_LOG("gbm_bo_create_with_modifiers2(%ux%u fmt=0x%08x flags=0x%x): "
                 "no list -> gbm_bo_create\n", width, height, format, flags);
        return plain_fn ? plain_fn(dev, width, height, format, flags) : NULL;
    }

    uint32_t fixed_count = 0;
    const uint64_t *fixed = mali_fixup_modifier_list(modifiers, count,
                                                     width, height, format,
                                                     &fixed_count);
    SHIM_LOG("gbm_bo_create_with_modifiers2(%ux%u fmt=0x%08x flags=0x%x): "
             "%u -> %u modifiers\n", width, height, format, flags, count,
             fixed_count);

    if (real2)
        return real2(dev, width, height, format, fixed, fixed_count, flags);
    /* The vendor gbm has no flags-aware modifier entry point. */
    return gbm_bo_create_with_modifiers(dev, width, height, format,
                                        fixed, fixed_count);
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

/* Mesa 21+ single-plane helper used by Xwayland/glamor. */
int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane)
{
    static int (*real_fn)(struct gbm_bo *, int);
    static int (*fd_fn)(struct gbm_bo *);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_bo_get_fd_for_plane");
    if (real_fn)
        return real_fn(bo, plane);
    if (!fd_fn)
        fd_fn = dlsym(RTLD_NEXT, "gbm_bo_get_fd");
    if (!fd_fn) {
        errno = ENOSYS;
        return -1;
    }
    if (plane != 0) {
        SHIM_LOG("gbm_bo_get_fd_for_plane(plane=%d): Mali is single-plane, "
                 "EINVAL\n", plane);
        errno = EINVAL;
        return -1;
    }
    return fd_fn(bo);
}

/* Mesa's gbm_bo_get_bpp() is a pure format lookup table.  Forward when a
 * real Mesa libgbm is on the link map; otherwise use the table. */
uint32_t gbm_bo_get_bpp(struct gbm_bo *bo)
{
    static uint32_t (*real_fn)(struct gbm_bo *);
    static uint32_t (*get_format)(struct gbm_bo *);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_bo_get_bpp");
    if (real_fn)
        return real_fn(bo);

    if (!get_format)
        get_format = dlsym(RTLD_NEXT, "gbm_bo_get_format");
    if (!get_format)
        return 0;

    switch (get_format(bo)) {
    default:
        return 0;
    case SHIM_FOURCC('C', '8', ' ', ' '):
    case SHIM_FOURCC('R', '8', ' ', ' '):
    case SHIM_FOURCC('R', 'G', 'B', '8'):
    case SHIM_FOURCC('B', 'G', 'R', '8'):
        return 8;
    case SHIM_FOURCC('R', '1', '6', ' '):
    case SHIM_FOURCC('G', 'R', '8', '8'):
    case SHIM_FOURCC('X', 'R', '1', '2'):
    case SHIM_FOURCC('X', 'B', '1', '2'):
    case SHIM_FOURCC('R', 'X', '1', '2'):
    case SHIM_FOURCC('B', 'X', '1', '2'):
    case SHIM_FOURCC('A', 'R', '1', '2'):
    case SHIM_FOURCC('A', 'B', '1', '2'):
    case SHIM_FOURCC('R', 'A', '1', '2'):
    case SHIM_FOURCC('B', 'A', '1', '2'):
    case SHIM_FOURCC('X', 'R', '1', '5'):
    case SHIM_FOURCC('X', 'B', '1', '5'):
    case SHIM_FOURCC('R', 'X', '1', '5'):
    case SHIM_FOURCC('B', 'X', '1', '5'):
    case SHIM_FOURCC('A', 'R', '1', '5'):
    case SHIM_FOURCC('A', 'B', '1', '5'):
    case SHIM_FOURCC('R', 'A', '1', '5'):
    case SHIM_FOURCC('B', 'A', '1', '5'):
    case SHIM_FOURCC('R', 'G', '1', '6'):
    case SHIM_FOURCC('B', 'G', '1', '6'):
        return 16;
    case SHIM_FOURCC('R', 'G', '2', '4'):
    case SHIM_FOURCC('B', 'G', '2', '4'):
        return 24;
    case SHIM_FOURCC('R', 'G', '3', '2'):
    case SHIM_FOURCC('G', 'R', '3', '2'):
    case SHIM_FOURCC('X', 'R', '2', '4'):
    case SHIM_FOURCC('X', 'B', '2', '4'):
    case SHIM_FOURCC('R', 'X', '2', '4'):
    case SHIM_FOURCC('B', 'X', '2', '4'):
    case SHIM_FOURCC('A', 'R', '2', '4'):
    case SHIM_FOURCC('A', 'B', '2', '4'):
    case SHIM_FOURCC('R', 'A', '2', '4'):
    case SHIM_FOURCC('B', 'A', '2', '4'):
    case SHIM_FOURCC('X', 'R', '3', '0'):
    case SHIM_FOURCC('X', 'B', '3', '0'):
    case SHIM_FOURCC('R', 'X', '3', '0'):
    case SHIM_FOURCC('B', 'X', '3', '0'):
    case SHIM_FOURCC('A', 'R', '3', '0'):
    case SHIM_FOURCC('A', 'B', '3', '0'):
    case SHIM_FOURCC('R', 'A', '3', '0'):
    case SHIM_FOURCC('B', 'A', '3', '0'):
        return 32;
    case SHIM_FOURCC('X', 'B', '4', '8'):
    case SHIM_FOURCC('A', 'B', '4', '8'):
    case SHIM_FOURCC('X', 'B', '4', 'H'):
    case SHIM_FOURCC('A', 'B', '4', 'H'):
        return 64;
    }
}

/* Mesa 17+ pure fourcc helper; no device needed. */
char *gbm_format_get_name(uint32_t gbm_format, struct gbm_format_name_desc *desc)
{
    static char *(*real_fn)(uint32_t, struct gbm_format_name_desc *);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_format_get_name");
    if (real_fn)
        return real_fn(gbm_format, desc);

    if (!desc)
        return NULL;

    if (gbm_format == 1u /* GBM_BO_FORMAT_ARGB8888 */)
        gbm_format = SHIM_FOURCC('A', 'R', '2', '4');
    else if (gbm_format == 0u /* GBM_BO_FORMAT_XRGB8888 */)
        gbm_format = SHIM_FOURCC('X', 'R', '2', '4');

    desc->name[0] = (char)(gbm_format & 0xff);
    desc->name[1] = (char)((gbm_format >> 8) & 0xff);
    desc->name[2] = (char)((gbm_format >> 16) & 0xff);
    desc->name[3] = (char)((gbm_format >> 24) & 0xff);
    desc->name[4] = '\0';
    return desc->name;
}

/* xdg-desktop-portal ScreenCast links this symbol directly; Mali is
 * single-plane so 1 means "supported".  Forward when Mesa is on the map. */
int gbm_device_get_format_modifier_plane_count(struct gbm_device *dev,
                                               uint32_t format, uint64_t modifier)
{
    static int (*real_fn)(struct gbm_device *, uint32_t, uint64_t);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "gbm_device_get_format_modifier_plane_count");
    if (real_fn)
        return real_fn(dev, format, modifier);

    (void)dev;
    (void)format;
    (void)modifier;
    return 1;
}

/* ================================================================== */
/* EGL helpers                                                        */
/* ================================================================== */

static void *shim_real_gpa(const char *name)
{
    typedef void *(*gpa_fn)(const char *);
    static gpa_fn gpa;
    static __thread int in_call;
    void *ret;

    if (!gpa)
        gpa = (gpa_fn)dlsym(RTLD_NEXT, "eglGetProcAddress");
    if (!gpa || in_call)
        return NULL;
    in_call = 1;
    ret = gpa(name);
    in_call = 0;
    return ret;
}

/* EGL 1.5 uses EGLAttrib (intptr_t) pairs; the KHR/EXT entry points use
 * EGLint (32-bit) pairs.  Always convert to avoid silent ABI mismatch. */
static EGLint *shim_attribs_to_int(const EGLAttrib *in, EGLint *buf, size_t cap)
{
    size_t i = 0;

    if (!in)
        return NULL;
    while (in[i] != EGL_NONE && i + 2 < cap) {
        buf[i] = (EGLint)in[i];
        buf[i + 1] = (EGLint)in[i + 1];
        i += 2;
    }
    buf[i] = EGL_NONE;
    return buf;
}

static int shim_is_wl_display(const void *p)
{
    static const void *wl_display_iface;

    if (!p)
        return 0;
    if (!wl_display_iface) {
        void *h;
        wl_display_iface = dlsym(RTLD_DEFAULT, "wl_display_interface");
        if (!wl_display_iface) {
            h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
            if (h)
                wl_display_iface = dlsym(h, "wl_display_interface");
        }
    }
    if (!wl_display_iface)
        return 0;
    return *(const void *const *)p == wl_display_iface;
}

static int shim_is_xcb_mode(void)
{
    const char *qpa = getenv("QT_QPA_PLATFORM");

    return qpa && strncmp(qpa, "xcb", 3) == 0;
}

/*
 * Only the real Mali EGL needs the "Mali-specific" rejections/fallbacks.
 * The shim is session-wide LD_PRELOAD; app wrappers (firefox/obs/xwayland)
 * swap libEGL back to Mesa while keeping LD_PRELOAD, so gating on the
 * actual provider avoids breaking Mesa's X11 EGL.
 */
static int shim_real_egl_is_mali(void)
{
    static int cached = -1;

    if (cached < 0) {
        void *fn = dlsym(RTLD_NEXT, "eglGetDisplay");
        Dl_info info;

        cached = 0;
        if (fn && dladdr(fn, &info) && info.dli_fname) {
            char resolved[PATH_MAX];

            SHIM_LOG("EGL provider: %s\n", info.dli_fname);
            if (realpath(info.dli_fname, resolved))
                SHIM_LOG("EGL provider (resolved): %s\n", resolved);
            if (strstr(info.dli_fname, "libmali") ||
                strstr(info.dli_fname, "/server-egl/") ||
                (realpath(info.dli_fname, resolved) &&
                 strstr(resolved, "libmali")))
                cached = 1;
        }
    }
    return cached;
}

/*
 * libmali is Wayland/GBM only: no X11/xcb/DRI2/DRI3 support.  Passing an
 * X11 Display* to it is undefined, so reject and let the app fall back to
 * Mesa/GLX.  Offsets match 64-bit Xlib Display (proto_major/minor @24/@28).
 */
static int shim_is_x11_display(const void *p)
{
    void *x11;
    uint32_t major = 0, minor = 0;

    if (!p || shim_is_wl_display(p))
        return 0;
    if (shim_is_xcb_mode())
        return 1;
    x11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (!x11)
        return 0;
    memcpy(&major, (const char *)p + 24, sizeof(major));
    memcpy(&minor, (const char *)p + 28, sizeof(minor));
    return major == 11 && minor == 0;
}

static int rejected_x11_display;

/* ================================================================== */
/* EGL platform / display                                             */
/* ================================================================== */

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
    static EGLDisplay (*real_fn)(EGLNativeDisplayType);

    if (shim_real_egl_is_mali() && display_id &&
        shim_is_x11_display(display_id)) {
        rejected_x11_display = 1;
        SHIM_LOG("eglGetDisplay(X11 %p): rejected, libmali has no X11 "
                 "support\n", display_id);
        return EGL_NO_DISPLAY;
    }
    if (shim_real_egl_is_mali() && !display_id &&
        (rejected_x11_display || shim_is_xcb_mode())) {
        SHIM_LOG("eglGetDisplay(DEFAULT): rejected in X11/xcb mode\n");
        return EGL_NO_DISPLAY;
    }
    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglGetDisplay");
    if (!real_fn) {
        errno = ENOSYS;
        return EGL_NO_DISPLAY;
    }
    return real_fn(display_id);
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display,
                                 const EGLAttrib *attrib_list)
{
    typedef EGLDisplay (*gpa_platform_fn)(EGLenum, void *, const EGLint *);
    gpa_platform_fn ext_fn;
    EGLint attrs[64];

    if (shim_real_egl_is_mali() &&
        (platform == EGL_PLATFORM_X11_KHR ||
         platform == EGL_PLATFORM_XCB_EXT)) {
        rejected_x11_display = 1;
        SHIM_LOG("eglGetPlatformDisplay(platform=0x%x): rejected, libmali "
                 "has no X11/XCB support\n", platform);
        return EGL_NO_DISPLAY;
    }
    ext_fn = (gpa_platform_fn)shim_real_gpa("eglGetPlatformDisplayEXT");
    if (ext_fn)
        return ext_fn(platform, native_display,
                      shim_attribs_to_int(attrib_list, attrs, 64));

    SHIM_LOG("eglGetPlatformDisplay(platform=0x%x): no EXT entry, falling "
             "back to eglGetDisplay\n", platform);
    return eglGetDisplay((EGLNativeDisplayType)native_display);
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
                                          void *native_window,
                                          const EGLAttrib *attrib_list)
{
    typedef EGLSurface (*gpa_window_fn)(EGLDisplay, EGLConfig, void *, const EGLint *);
    gpa_window_fn ext_fn;
    static EGLSurface (*legacy_fn)(EGLDisplay, EGLConfig, void *, const EGLint *);
    EGLint attrs[64];
    EGLint *a = shim_attribs_to_int(attrib_list, attrs, 64);

    ext_fn = (gpa_window_fn)shim_real_gpa("eglCreatePlatformWindowSurfaceEXT");
    if (ext_fn)
        return ext_fn(dpy, config, native_window, a);

    if (!legacy_fn)
        legacy_fn = dlsym(RTLD_NEXT, "eglCreateWindowSurface");
    if (!legacy_fn) {
        errno = ENOSYS;
        return EGL_NO_SURFACE;
    }
    SHIM_LOG("eglCreatePlatformWindowSurface: EXT missing, using legacy "
             "eglCreateWindowSurface\n");
    return legacy_fn(dpy, config, native_window, a);
}

EGLSurface eglCreatePlatformPixmapSurface(EGLDisplay dpy, EGLConfig config,
                                          void *native_pixmap,
                                          const EGLAttrib *attrib_list)
{
    typedef EGLSurface (*gpa_pixmap_fn)(EGLDisplay, EGLConfig, void *, const EGLint *);
    gpa_pixmap_fn ext_fn;
    static EGLSurface (*legacy_fn)(EGLDisplay, EGLConfig, void *, const EGLint *);
    EGLint attrs[64];
    EGLint *a = shim_attribs_to_int(attrib_list, attrs, 64);

    ext_fn = (gpa_pixmap_fn)shim_real_gpa("eglCreatePlatformPixmapSurfaceEXT");
    if (ext_fn)
        return ext_fn(dpy, config, native_pixmap, a);

    if (!legacy_fn)
        legacy_fn = dlsym(RTLD_NEXT, "eglCreatePixmapSurface");
    if (!legacy_fn) {
        errno = ENOSYS;
        return EGL_NO_SURFACE;
    }
    SHIM_LOG("eglCreatePlatformPixmapSurface: EXT missing, using legacy "
             "eglCreatePixmapSurface\n");
    return legacy_fn(dpy, config, native_pixmap, a);
}

/* ================================================================== */
/* EGL config / context fallbacks                                     */
/* ================================================================== */

EGLBoolean eglBindAPI(EGLenum api)
{
    static EGLBoolean (*real_fn)(EGLenum);

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglBindAPI");
    if (!real_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    if (shim_real_egl_is_mali() && api == EGL_OPENGL_API) {
        SHIM_LOG("eglBindAPI(EGL_OPENGL_API) -> EGL_OPENGL_ES_API\n");
        api = EGL_OPENGL_ES_API;
    }
    return real_fn(api);
}

/*
 * libmali only exposes OpenGL ES configs.  Ask the real provider first so
 * Mesa is never affected; on failure under libmali, rewrite desktop GL to
 * ES2, then relax depth/stencil, then try a minimal window config.
 */
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    static EGLBoolean (*real_fn)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLint translated[128];
    EGLint relaxed[128];
    bool changed = false;
    EGLBoolean ok;

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglChooseConfig");
    if (!real_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }

    ok = real_fn(dpy, attrib_list, configs, config_size, num_config);
    if ((ok && num_config && *num_config > 0) || !attrib_list)
        return ok;
    if (!shim_real_egl_is_mali())
        return ok;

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
    }

    if (changed) {
        ok = real_fn(dpy, translated, configs, config_size, num_config);
        if (ok && num_config && *num_config > 0) {
            SHIM_LOG("eglChooseConfig ES2 retry: %d configs\n", *num_config);
            return ok;
        }
        int j = 0;
        for (int i = 0; translated[i] != EGL_NONE && i + 1 < 127; i += 2) {
            if (translated[i] == 0x3026) /* EGL_STENCIL_SIZE */
                continue;
            if (translated[i] == 0x3025) { /* EGL_DEPTH_SIZE */
                relaxed[j++] = 0x3025;
                relaxed[j++] = 16;
                continue;
            }
            relaxed[j++] = translated[i];
            relaxed[j++] = translated[i + 1];
        }
        relaxed[j] = EGL_NONE;
        ok = real_fn(dpy, relaxed, configs, config_size, num_config);
        if (ok && num_config && *num_config > 0)
            return ok;
    }

    {
        static const EGLint minimal[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE
        };
        ok = real_fn(dpy, minimal, configs, config_size, num_config);
        SHIM_LOG("eglChooseConfig minimal fallback: ok=%u num=%d\n", ok,
                 num_config ? *num_config : -1);
    }
    return ok;
}

/*
 * EGL 1.5 sync objects: libmali only has the KHR variants via GPA, while
 * newer Qt/GTK/Chromium link the 1.5 core names directly.  Convert the
 * EGLAttrib attribute pairs to EGLint pairs on the way through.
 */
EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list)
{
    typedef EGLSync (*gpa_fn)(EGLDisplay, EGLenum, const EGLint *);
    gpa_fn khr_fn;
    EGLint attrs[64];

    khr_fn = (gpa_fn)shim_real_gpa("eglCreateSyncKHR");
    if (!khr_fn) {
        SHIM_LOG("eglCreateSync: no eglCreateSyncKHR, ENOSYS\n");
        errno = ENOSYS;
        return NULL;
    }
    return khr_fn(dpy, type, shim_attribs_to_int(attrib_list, attrs, 64));
}

EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync)
{
    typedef EGLBoolean (*gpa_fn)(EGLDisplay, EGLSync);
    gpa_fn khr_fn = (gpa_fn)shim_real_gpa("eglDestroySyncKHR");

    if (!khr_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    return khr_fn(dpy, sync);
}

EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout)
{
    typedef EGLint (*gpa_fn)(EGLDisplay, EGLSync, EGLint, EGLTime);
    gpa_fn khr_fn = (gpa_fn)shim_real_gpa("eglClientWaitSyncKHR");

    if (!khr_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    return khr_fn(dpy, sync, flags, timeout);
}

EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags)
{
    typedef EGLBoolean (*gpa_fn)(EGLDisplay, EGLSync, EGLint);
    gpa_fn khr_fn = (gpa_fn)shim_real_gpa("eglWaitSyncKHR");

    if (!khr_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    return khr_fn(dpy, sync, flags);
}

EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute,
                            EGLAttrib *value)
{
    typedef EGLBoolean (*gpa_fn)(EGLDisplay, EGLSync, EGLint, EGLint *);
    gpa_fn khr_fn = (gpa_fn)shim_real_gpa("eglGetSyncAttribKHR");
    EGLint v = 0;
    EGLBoolean ok;

    if (!khr_fn) {
        errno = ENOSYS;
        return EGL_FALSE;
    }
    ok = khr_fn(dpy, sync, attribute, &v);
    if (ok && value)
        *value = (EGLAttrib)v;
    return ok;
}

/*
 * EGL 1.5 core image entry points (Qt6 multimedia links these directly).
 * Convert the EGLAttrib attribute list to EGLint for the KHR variant.
 */
EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                        EGLClientBuffer buffer, const EGLAttrib *attrib_list)
{
    typedef EGLImage (*gpa_fn)(EGLDisplay, EGLContext, EGLenum,
                               EGLClientBuffer, const EGLint *);
    gpa_fn khr_fn;
    static EGLImage (*core_fn)(EGLDisplay, EGLContext, EGLenum,
                               EGLClientBuffer, const EGLAttrib *);
    EGLint attrs[64];
    EGLint *a = shim_attribs_to_int(attrib_list, attrs, 64);

    khr_fn = (gpa_fn)shim_real_gpa("eglCreateImageKHR");
    if (khr_fn)
        return khr_fn(dpy, ctx, target, buffer, a);

    if (!core_fn)
        core_fn = dlsym(RTLD_NEXT, "eglCreateImage");
    if (core_fn)
        return core_fn(dpy, ctx, target, buffer, attrib_list);

    errno = ENOSYS;
    return NULL;
}

EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image)
{
    typedef EGLBoolean (*gpa_fn)(EGLDisplay, EGLImage);
    gpa_fn khr_fn = (gpa_fn)shim_real_gpa("eglDestroyImageKHR");
    static EGLBoolean (*core_fn)(EGLDisplay, EGLImage);

    if (khr_fn)
        return khr_fn(dpy, image);

    if (!core_fn)
        core_fn = dlsym(RTLD_NEXT, "eglDestroyImage");
    if (core_fn)
        return core_fn(dpy, image);

    errno = ENOSYS;
    return EGL_FALSE;
}

/*
 * EGL context fallback:
 * 1. Call the real eglCreateContext first; Mesa always wins.
 * 2. On failure under libmali, refuse an explicit desktop GL profile
 *    instead of handing out a GLES context pretending to be desktop GL.
 * 3. Otherwise normalize the EGL 1.5 core attributes to EGL 1.4 ES, clamp
 *    the version to 2..3 and retry ES2 after an ES3 failure.
 */
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                            const EGLint *attrib_list)
{
    static EGLContext (*real_fn)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    static EGLenum (*query_api_fn)(void);
    static EGLBoolean (*bind_api_fn)(EGLenum);
    EGLint clean[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLint major = 2;
    EGLContext ctx;

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglCreateContext");
    if (!real_fn) {
        errno = ENOSYS;
        return NULL;
    }

    ctx = real_fn(dpy, config, share_context, attrib_list);
    if (ctx)
        return ctx;
    if (!shim_real_egl_is_mali())
        return NULL;

    if (attrib_list) {
        for (int i = 0; i < 32 && attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_OPENGL_PROFILE_MASK) {
                SHIM_LOG("eglCreateContext: explicit desktop GL profile "
                         "(0x%x), refusing to fake it\n", attrib_list[i + 1]);
                return NULL;
            }
        }
        for (int i = 0; i < 32 && attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_MAJOR_VERSION ||
                attrib_list[i] == EGL_CONTEXT_CLIENT_VERSION) {
                major = attrib_list[i + 1];
                break;
            }
        }
    }

    if (!query_api_fn)
        query_api_fn = dlsym(RTLD_NEXT, "eglQueryAPI");
    if (query_api_fn && query_api_fn() != EGL_OPENGL_ES_API) {
        SHIM_LOG("eglCreateContext: current API is not OpenGL ES, not "
                 "substituting a GLES context\n");
        return NULL;
    }

    if (major < 2)
        major = 2;
    if (major > 3)
        major = 3;

    if (!bind_api_fn)
        bind_api_fn = dlsym(RTLD_NEXT, "eglBindAPI");
    if (bind_api_fn)
        bind_api_fn(EGL_OPENGL_ES_API);

    clean[1] = major;
    ctx = real_fn(dpy, config, share_context, clean);
    if (!ctx && major > 2) {
        clean[1] = 2;
        SHIM_LOG("eglCreateContext: retrying with ES2\n");
        ctx = real_fn(dpy, config, share_context, clean);
    }
    SHIM_LOG("eglCreateContext fallback: ES%d cfg=%p -> %p\n", clean[1],
             config, ctx);
    return ctx;
}

/* ================================================================== */
/* EGL eglGetProcAddress                                              */
/* ================================================================== */
/*
 * Exporting the symbols is not enough: epoxy/GLAD/Chromium/SDL often
 * resolve EGL 1.5 entry points via eglGetProcAddress.  libmali (EGL 1.4)
 * returns NULL for core names, so hand out our shims instead.
 */
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
    static __eglMustCastToProperFunctionPointerType (*real_fn)(const char *);

    if (procname) {
        if (strcmp(procname, "eglGetDisplay") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglGetDisplay;
        if (strcmp(procname, "eglChooseConfig") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglChooseConfig;
        if (strcmp(procname, "eglCreateContext") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglCreateContext;
        if (strcmp(procname, "eglGetPlatformDisplay") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay;
        if (strcmp(procname, "eglCreatePlatformWindowSurface") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurface;
        if (strcmp(procname, "eglCreatePlatformPixmapSurface") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglCreatePlatformPixmapSurface;
        if (strcmp(procname, "eglCreateImage") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglCreateImage;
        if (strcmp(procname, "eglDestroyImage") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglDestroyImage;
        if (strcmp(procname, "eglCreateSync") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglCreateSync;
        if (strcmp(procname, "eglDestroySync") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglDestroySync;
        if (strcmp(procname, "eglClientWaitSync") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglClientWaitSync;
        if (strcmp(procname, "eglWaitSync") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglWaitSync;
        if (strcmp(procname, "eglGetSyncAttrib") == 0)
            return (__eglMustCastToProperFunctionPointerType)eglGetSyncAttrib;
    }

    if (!real_fn)
        real_fn = dlsym(RTLD_NEXT, "eglGetProcAddress");
    return real_fn ? real_fn(procname) : NULL;
}
