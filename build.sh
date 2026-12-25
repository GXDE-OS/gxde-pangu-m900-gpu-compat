#!/bin/bash
# ============================================================
# gxde-pangu-m900-gpu-compat 构建脚本
# 用法: ./build.sh
#   - 在 arm64 机器上本机构建；
#   - 在 amd64 机器上使用 gcc-aarch64-linux-gnu 交叉构建 arm64 包。
# 依赖: dpkg-buildpackage, debhelper, gcc (arm64)
#       或 gcc-aarch64-linux-gnu (amd64 交叉)
# ============================================================
set -e
cd "$(dirname "$0")"

echo "==> 构建 gxde-pangu-m900-gpu-compat ..."
# -b 仅二进制; -us -uc 不签名; -d 跳过 build-dep 检查
if [ "$(dpkg --print-architecture)" = "arm64" ]; then
    dpkg-buildpackage -b -us -uc -d
else
    if ! command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
        echo "缺少交叉编译器：请安装 gcc-aarch64-linux-gnu" >&2
        exit 1
    fi
    dpkg-buildpackage -b -us -uc -d -a arm64
fi

echo
echo "==> 产物:"
ls -lh ../gxde-pangu-m900-gpu-compat_*.deb
