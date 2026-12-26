# 维护注意事项

> 从 [gxde-hisi-9000c-gpu-compat 1.1.0](https://gitee.com/GXDE-OS/gxde-hisi-9000c-gpu-compat)
> 移植的工程化条目，按盘古 M900（Mali-G52 / libmali.so.0.23.0）适配。
> 改 shim、启动器或打包前请先读一遍。

1. **`server-egl/` 随包提供**，符号链接指向 `../libmali.so.0.23.0`：
   `libEGL.so[.1]` / `libgbm.so[.1]` / `libGLESv2.so[.2]` / `libwayland-egl.so[.1]`。
   源树里用相对链接，dpkg 打包后保持指向私有 libmali。不要把这些链接指向
   系统 Mesa 或开发机上的调试目录。

2. **Xwayland 必须走 `xwayland-mesa`**：libmali 是 OpenGL ES only EGL 1.4，
   Xwayland/glamor 需要桌面 GL，且 Mali GBM 需要 DRM master fd。不要去掉
   `WLR_XWAYLAND=$M900_DIR/xwayland-mesa`；wrapper 会 unset
   `LD_PRELOAD` / `LD_LIBRARY_PATH` 并禁用 Vulkan ICD。

3. **不要设置 `WLR_EGL_NO_MODIFIERS` / `KYWC_EGL_NO_MODIFIERS`**：libmali
   只声明 `DRM_FORMAT_MOD_LINEAR`，flakewm/wlcom 能正确处理；强制 INVALID
   会破坏 Qt/GL 客户端。这与 9000c hisi 栈相反，不要照搬 9000c 的启动器设置。

4. **`WLR_BACKENDS=drm,libinput` 要显式设置**，并 unset
   `WAYLAND_DISPLAY` / `WAYLAND_SOCKET` / `DISPLAY`：flakewm 的
   `ky_backend_autocreate()` 看到这些变量就会走嵌套后端分支。`DISPLAY`
   由 flakewm 在 Xwayland ready 后自行 setenv。

5. **内核与设备节点是硬前提**：`uname -r` 含 `pangu` 且存在 `/dev/mali0`；
   否则 `startflakewm_m900` 会回退到软件 flakewm 会话，避免黑屏。

6. **命名必须同步**：`startflakewm_m900`、`gxde-flakewm-m900.desktop`、
   `startgxde_wlcom_m900`、`gxde-wlcom-m900.desktop` 与 `debian/postinst` /
   `postrm` 中的会话名要保持一致；改名时一起改，并同步 `debian/control` 描述。

7. **shim 是构建时编译的**：`libmali_compat_shim.so` 由 `debian/rules` 调用
   顶层 `Makefile` 从 `mali_compat_shim.c` 编译生成。改动 shim 源码后必须
   重新 `./build.sh`，不要手工拷贝旧的 `.so` 进 `src/`。

8. **`gbm_bo_create_with_modifiers2` 的 ABI 必须跟 `<gbm.h>` 一致**（1.1.0 修）：
   原型是 `(gbm, w, h, format, modifiers, count, flags)`，flags 在最后。
   1.0.25 之前的 hisi shim（以及本包移植前的 shim）误写成
   `(..., flags, modifiers, count)`，任何直接链接该符号的客户端都会把
   count 当指针解引用。不要手写漂移的原型；shim 顶部保留 Mesa 兼容签名。

9. **`eglGetProcAddress` 必须继续拦截**：libmali 是 EGL 1.4，GPA 对
   `eglCreateImage` / `eglCreateSync` / `eglCreatePlatformWindowSurface` /
   `eglGetPlatformDisplay` 这类核心 1.5 名字返回 NULL（只有 EXT/KHR 名字
   可用）。删掉拦截，GTK4/epoxy、Chromium、SDL 经 GPA 解析的组件会再次
   加载失败。以后新增 1.5 入口时，记得同时更新 `eglGetProcAddress` 的分发表。

10. **X11/XCB Display 拒绝是有意行为**：libmali 没有 X11 支持，会话级
    `LD_LIBRARY_PATH=server-egl` 会让 X11 客户端把 `Display*` 交给 libmali，
    行为未定义。正确做法是返回 `EGL_NO_DISPLAY` 让调用方回退 Mesa/GLX。
    拒绝只在 **真实 libmali EGL provider** 上生效（用 `dladdr` + realpath
    判断），firefox/obs/xwayland-mesa 这类把 `libEGL` 换回 Mesa 的进程
    不会被误伤。

11. **调试开关是 `MALI_SHIM_DEBUG=1`**，默认完全静默，日志前缀 `[mali-shim]`。
    覆盖 modifier 改写、EGL 回退、X11 拒绝、context/config 兜底与 EGL provider
    识别。不要改成默认开启：每帧 buffer 分配会刷屏。

12. **加新的 GPU 客户端后跑符号审计**：
    ```bash
    SHIM=$PWD/src/usr/lib/gxde-pangu-m900-gpu-compat/libmali_compat_shim.so \
        tools/audit-symbols.sh
    ```
    它找出 NEEDED `libgbm`/`libEGL` 但未定义符号不在 `libmali` + shim
    导出集里的二进制。带 `BIND_NOW` 的二进制差集非空就会在 ld.so 阶段退出。

13. **构建期自检**：`make check` 调用 `tools/shim-selftest.sh`，检查所有必须
    导出的符号并 dlopen 调用 `gbm_format_get_name()`（纯 fourcc 格式化，无 GPU）。
    `debian/rules` 在打包时执行它；CI 在 push/PR 上执行构建、自检和 shellcheck。

14. **编译依赖**：`libwayland-dev` 只用于构建只读探针 `wayland-globals`
    （供 `gxde-pangu-m900-verify` 枚举 globals）。缺少头文件时 `Makefile`
    自动跳过探针，shim 本身不需要任何 `-dev` 头文件，因此在目标 M900 机器上
    仅用 `debhelper` + `gcc` 就能 `./build.sh`。

15. **`gxde-pangu-m900-verify` 是只读检查**：从 SSH/TTY 运行时没有会话的
    `LD_LIBRARY_PATH` / `LD_PRELOAD`，相关项为 WARN 属正常；从桌面终端运行
    才能看到合成器 maps 与 `eglinfo` 的真实结果。出现 FAIL 时重点看合成器
    是否加载了 `libmali.so.0.23.0`、Xwayland 是否误加载了 libmali。

16. **IDE 编辑陷阱**：如果 `.c` 源文件在 IDE 里处于打开状态，通过其他方式
    编辑磁盘文件可能被编辑器缓冲覆盖。改 shim 源码后务必确认磁盘上的内容
    与预期一致，再构建。

17. **`/usr/local/bin` 劫持清单**：`dedit`、`firefox`、`gxde-editor`、
    `gxde-movie`、`obs` 剥离 Mali 环境走 Mesa；`obs` / `gxde-movie` 还禁用
    Vulkan ICD。`.desktop` 的 `Exec=<app> %U` 按 PATH 解析，`/usr/local/bin`
    优先于 `/usr/bin`，故无需改桌面文件。新增此类劫持时同步 dpkg 打包路径、
    lintian overrides 与 changelog。

18. **CI tag 构建只保留 arm64**：GXDE 的 `building-deb.yml` 会拉起固定多架构
    矩阵（含必然失败的 i386 leg），本包是 `Architecture: arm64`，因此
    `.github/workflows/building.yml` 的 tag 构建直接调用
    `building-deb-base-arm64.yml`。
