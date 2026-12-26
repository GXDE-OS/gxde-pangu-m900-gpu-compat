#!/bin/sh
# shim-selftest.sh — 构建期/CI 用的最小自检，不需要 GPU、不需要 libmali。
#
# 1) 确认所有必须导出的符号都在（缺一个，会话里就是 undefined symbol）。
# 2) dlopen shim，调用 gbm_format_get_name()（纯 fourcc 格式化，无 GPU）。
#
# 真机上的 EGL/GBM 冒烟测试见 gxde-pangu-m900-verify。
set -eu

SHIM=${1:-src/usr/lib/gxde-pangu-m900-gpu-compat/libmali_compat_shim.so}
CC=${CC:-cc}

if [ ! -f "$SHIM" ]; then
    echo "selftest: missing $SHIM (run make first)" >&2
    exit 1
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/m900-selftest.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

nm -D --defined-only "$SHIM" | awk '{print $3}' | sed 's/@.*//' | sort -u \
    > "$tmp/exports"

required="
drmGetRenderDeviceNameFromFd
eglBindAPI
eglChooseConfig
eglClientWaitSync
eglCreateContext
eglCreateImage
eglCreatePlatformPixmapSurface
eglCreatePlatformWindowSurface
eglCreateSync
eglDestroyImage
eglDestroySync
eglGetDisplay
eglGetPlatformDisplay
eglGetProcAddress
eglGetSyncAttrib
eglWaitSync
gbm_bo_create
gbm_bo_create_with_modifiers
gbm_bo_create_with_modifiers2
gbm_bo_get_bpp
gbm_bo_get_fd_for_plane
gbm_device_get_format_modifier_plane_count
gbm_format_get_name
gbm_surface_create_with_modifiers2
"

missing=0
for sym in $required; do
    if ! grep -qx "$sym" "$tmp/exports"; then
        echo "selftest: missing exported symbol: $sym" >&2
        missing=1
    fi
done
[ "$missing" -eq 0 ] || exit 1

cat > "$tmp/load.c" <<'EOF'
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

struct fmt_name_desc { char name[5]; };

int main(int argc, char **argv)
{
    void *h;
    char *(*fn)(unsigned int, struct fmt_name_desc *);
    struct fmt_name_desc desc;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <shim.so>\n", argv[0]);
        return 2;
    }
    h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "selftest: dlopen failed: %s\n", dlerror());
        return 1;
    }
    if (!dlsym(h, "eglGetProcAddress")) {
        fprintf(stderr, "selftest: eglGetProcAddress not resolvable\n");
        return 1;
    }
    *(void **)(&fn) = dlsym(h, "gbm_format_get_name");
    if (!fn) {
        fprintf(stderr, "selftest: gbm_format_get_name not resolvable\n");
        return 1;
    }
    if (!fn(0x34325258u /* XR24 */, &desc) || strcmp(desc.name, "XR24") != 0) {
        fprintf(stderr, "selftest: gbm_format_get_name(XR24) = '%s'\n", desc.name);
        return 1;
    }
    if (strcmp(fn(1u /* GBM_BO_FORMAT_ARGB8888 */, &desc) ? desc.name : "", "AR24") != 0) {
        fprintf(stderr, "selftest: gbm_format_get_name(ARGB8888) = '%s'\n", desc.name);
        return 1;
    }
    dlclose(h);
    return 0;
}
EOF

"$CC" -O2 -Wall -Wextra -o "$tmp/load" "$tmp/load.c" -ldl
"$tmp/load" "$SHIM"

echo "selftest: OK ($SHIM)"
