#!/bin/bash
# gxde-pangu-m900-verify — 检查 M900 硬件加速会话是否真的成立。
#
# 只读：不启动合成器、不改任何配置。适合装完包、升级后、或怀疑“掉回
# 软件渲染”时跑一遍。退出码 0 表示没有 FAIL（WARN 不影响）。
#
# 覆盖：
#   1. 内核 / 会话类型
#   2. 本包、libmali 与 shim 是否就位，会话环境是否注入
#   3. 合成器是否真的加载了私有 libmali
#   4. portal 是否在跑、Xwayland 是否走 Mesa
#   5. Wayland globals / eglinfo（可选）

set -u

SHIM_DIR=${GXDE_VERIFY_SHIM_DIR:-/usr/lib/gxde-pangu-m900-gpu-compat}
GLOBALS=${GXDE_VERIFY_GLOBALS:-$SHIM_DIR/wayland-globals}
FAIL=0
WARN=0

ok()   { printf 'PASS  %s\n' "$*"; }
warn() { printf 'WARN  %s\n' "$*"; WARN=$((WARN + 1)); }
bad()  { printf 'FAIL  %s\n' "$*"; FAIL=$((FAIL + 1)); }

have() { command -v "$1" >/dev/null 2>&1; }

echo "== 内核 / 会话 =="
case "$(uname -r)" in
    *pangu*) ok "kernel $(uname -r)" ;;
    *)       bad "kernel $(uname -r) 不是 pangu 系列（Mali kbase 驱动不可用）" ;;
esac
if [ "${XDG_SESSION_TYPE:-}" = "wayland" ]; then
    ok "XDG_SESSION_TYPE=wayland"
else
    warn "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-未设置}（应在 Wayland 会话里跑）"
fi

echo
echo "== 包 / shim =="
if [ -f "$SHIM_DIR/libmali_compat_shim.so" ]; then
    ok "$SHIM_DIR/libmali_compat_shim.so"
else
    bad "缺少 $SHIM_DIR/libmali_compat_shim.so（包没装？）"
fi
if [ -f "$SHIM_DIR/libmali.so.0.23.0" ]; then
    ok "$SHIM_DIR/libmali.so.0.23.0"
else
    bad "缺少 $SHIM_DIR/libmali.so.0.23.0（厂商 libmali 未安装？）"
fi
if [ -e "$SHIM_DIR/server-egl/libEGL.so.1" ]; then
    ok "$SHIM_DIR/server-egl/libEGL.so.1"
else
    bad "缺少 $SHIM_DIR/server-egl/libEGL.so.1"
fi
case "${LD_LIBRARY_PATH:-}" in
    *gxde-pangu-m900-gpu-compat/server-egl*) ok "会话 LD_LIBRARY_PATH 指向 M900 server-egl" ;;
    *) warn "当前 shell 的 LD_LIBRARY_PATH 不含 server-egl（从桌面终端启动才继承）" ;;
esac
case "${LD_PRELOAD:-}" in
    *libmali_compat_shim.so*) ok "会话 LD_PRELOAD 含 libmali_compat_shim.so" ;;
    *) warn "当前 shell 的 LD_PRELOAD 不含 shim（从桌面终端启动才继承）" ;;
esac

echo
echo "== 合成器服务端 =="
comp=""
for name in flakewm gxde-wlcom; do
    if have pgrep; then
        pid=$(pgrep -x "$name" 2>/dev/null | head -n1 || true)
        if [ -n "$pid" ]; then
            comp=$pid
            break
        fi
    fi
done
if [ -n "$comp" ] && [ -r "/proc/$comp/maps" ]; then
    if grep -q 'libmali.so.0.23.0' "/proc/$comp/maps" 2>/dev/null; then
        ok "合成器 (pid $comp) 加载了 libmali.so.0.23.0（Mali 服务端 EGL）"
    else
        bad "合成器 (pid $comp) 没有加载 libmali.so.0.23.0，正在走 Mesa/软件渲染"
    fi
else
    warn "看不到合成器进程（容器/权限限制？），跳过服务端检查"
fi

echo
echo "== Wayland globals =="
globals_out=""
if [ -x "$GLOBALS" ]; then
    globals_out=$("$GLOBALS" 2>/dev/null || true)
elif have wayland-info; then
    globals_out=$(wayland-info 2>/dev/null | sed -n \
        "s/^interface: '\([^']*\)', version: \([0-9]*\).*/\1\t\2/p" || true)
fi
if [ -n "$globals_out" ]; then
    if printf '%s\n' "$globals_out" | grep -q '^zwp_linux_dmabuf_v1'; then
        ok "zwp_linux_dmabuf_v1（Mesa/Xwayland 侧标准 dmabuf）"
    else
        warn "globals 里没有 zwp_linux_dmabuf_v1"
    fi
    if printf '%s\n' "$globals_out" | grep -q '^wl_drm'; then
        ok "wl_drm（legacy 客户端兜底）"
    fi
else
    warn "无法枚举 globals（缺 wayland-globals/wayland-info，或不在会话里）"
fi

echo
echo "== portal / Xwayland =="
if have systemctl; then
    if timeout 5 systemctl --user is-active --quiet xdg-desktop-portal-gxde 2>/dev/null; then
        ok "xdg-desktop-portal-gxde 在运行"
    else
        warn "xdg-desktop-portal-gxde 未运行（录屏/共享会不可用）"
    fi
fi
xp=""
if have pgrep; then
    xp=$(pgrep -x Xwayland 2>/dev/null | head -n1 || true)
fi
if [ -n "$xp" ] && [ -r "/proc/$xp/maps" ]; then
    if grep -q 'libmali.so.0.23.0' "/proc/$xp/maps" 2>/dev/null; then
        warn "Xwayland (pid $xp) 加载了 libmali；按设计它应走 Mesa（花屏风险）"
    else
        ok "Xwayland (pid $xp) 未加载 libmali（Mesa/llvmpipe 路径）"
    fi
else
    warn "看不到 Xwayland 进程，跳过检查"
fi

echo
echo "== EGL renderer（可选）=="
if have eglinfo && [ "${LD_LIBRARY_PATH:-}" != "" ]; then
    out=$(timeout 15 eglinfo -p wayland 2>&1 || true)
    if printf '%s' "$out" | grep -qi 'Mali-G52\|Mali'; then
        ok "eglinfo 报告 Mali-G52"
    elif printf '%s' "$out" | grep -qi 'llvmpipe'; then
        bad "eglinfo 报告 llvmpipe（软件渲染）"
    else
        warn "eglinfo 未能给出 renderer（无 DRM master/沙箱环境下属正常）"
    fi
else
    warn "未在 M900 会话环境中运行（或缺少 eglinfo），跳过 renderer 检查"
fi

echo
echo "== 结果: FAIL=$FAIL WARN=$WARN =="
if [ "$FAIL" -gt 0 ]; then
    echo "有 FAIL 项：请检查会话是否从 gxde-flakewm-m900 启动，并附上运行输出。"
    exit 1
fi
exit 0
