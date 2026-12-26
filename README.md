# gxde-pangu-m900-gpu-compat

盘古 M900（ARM Mali-G52，Bifrost r35p0）GPU 在 GXDE 下的硬件加速兼容层。

当前 GXDE 默认合成器是 **flakewm**，本包主入口是 `/usr/bin/startflakewm_m900`：
`/usr/share/wayland-sessions/gxde-flakewm-m900.desktop` 直接调用它，`debian/postinst`
也会把 M900 机器的 gxdm 默认会话设为 `gxde-flakewm-m900`。旧合成器 `gxde-wlcom`
的 `startgxde_wlcom_m900` 仍保留，仅用于兼容旧会话。

> 适用范围：运行 `5.4.18-hw15-pangu`（或 `linux-kernel-pangu-m900-arm64`）系列内核、
> 具备 `/dev/mali0` 的盘古 M900 设备。

## 1.1.0 改了什么

本版本把 [gxde-hisi-9000c-gpu-compat](https://gitee.com/GXDE-OS/gxde-hisi-9000c-gpu-compat)
1.0.25 / 1.1.0 的 shim 加固与工程化改动移植到 Mali-G52 栈：

- **修正 `gbm_bo_create_with_modifiers2` ABI**（flags 应在最后）；旧代码会让直接链接该符号的客户端参数错位。
- **EGL 1.5 补洞**：补 `eglCreatePlatformPixmapSurface`、`eglCreateImage`/`eglDestroyImage`、
  5 个 EGL 1.5 sync 入口、`eglGetProcAddress` 拦截、EGLAttrib→EGLint 属性转换；
  按真实 EGL provider 拒绝 X11/XCB Display；`eglChooseConfig`/`eglCreateContext`
  先走真实驱动，仅在 libmali 下做 GLES 兜底，不再用 ES 冒充显式桌面 GL。
- **GBM 补洞**：`gbm_bo_get_fd_for_plane`、`gbm_bo_get_bpp`、`gbm_format_get_name`、
  `gbm_device_get_format_modifier_plane_count`；保留 modifier 排序与 1x1 dmabuf 探针例外。
- **可观测性**：`MALI_SHIM_DEBUG=1` 打开 shim 调试日志（前缀 `[mali-shim]`，默认完全静默）。
- **自带验证**：`gxde-pangu-m900-verify` 只读检查会话是否真的走 Mali 硬加速；
  `tools/audit-symbols.sh` 自动审计 `gbm_*`/`egl*` 符号缺口。
- **工程化**：顶层 `Makefile` 带硬化编译和 `make check`；CI 在 push/PR 上跑构建、
  shellcheck 和自检，tag 构建只保留 arm64。

完整条目见 [debian/changelog](debian/changelog)，改代码前请读
[docs/maintenance.md](docs/maintenance.md)。

## 安装

### 从源码构建 deb

```bash
sudo apt install debhelper gcc libwayland-dev
./build.sh            # 在 arm64 机器上本机构建；amd64 用交叉编译器构建 arm64 包
sudo apt install ../gxde-pangu-m900-gpu-compat_1.1.0_arm64.deb
```

`libwayland-dev` 仅用于构建只读探针 `wayland-globals`；缺少头文件时 `Makefile`
会自动跳过它，shim 和 verify 脚本仍可正常构建。

安装/升级后重新登录（或重启），让 gxdm 进入 `gxde-flakewm-m900` 会话。
`debian/postinst` 只迁移“未设置”或旧默认会话，不会覆盖用户手动选择的其他会话。

## 验证

```bash
gxde-pangu-m900-verify
```

期望看到的关键项：

```
PASS  kernel 5.4.18-hw15-pangu
PASS  /usr/lib/gxde-pangu-m900-gpu-compat/libmali_compat_shim.so
PASS  /usr/lib/gxde-pangu-m900-gpu-compat/libmali.so.0.23.0
PASS  合成器 (...) 加载了 libmali.so.0.23.0（Mali 服务端 EGL）
PASS  Xwayland (...) 未加载 libmali（Mesa/llvmpipe 路径）
```

从 SSH/TTY 运行时没有会话环境变量，相关项会显示 WARN，属正常现象；请从桌面终端
运行，或出现在 Wayland 会话内。出现 `FAIL` 时按 [docs/maintenance.md](docs/maintenance.md)
排查。设置 `MALI_SHIM_DEBUG=1` 可看到 shim 的每次 modifier 改写与 EGL 回退。

```bash
eglinfo -p wayland | grep -E 'vendor|renderer|version'   # 会话内应为 Mali-G52
```

## 包内容

```
/usr/bin/startflakewm_m900                          # flakewm 硬件加速会话启动器（主入口）
/usr/bin/startgxde_wlcom_m900                       # 旧 gxde-wlcom 会话
/usr/bin/gxde-pangu-m900-verify                     # 只读会话自检
/usr/local/bin/{dedit,firefox,gxde-editor,gxde-movie,obs}
                                                    # 应用级启动劫持（剥离 Mali 环境）
/usr/lib/gxde-pangu-m900-gpu-compat/
├── libmali.so.0.23.0                               # 厂商 libmali（Mali-G52）
├── libmali_compat_shim.so                          # LD_PRELOAD 兼容 shim
├── mali_compat_shim.c                              # shim 源码
├── verify-session.sh                               # gxde-pangu-m900-verify 实现
├── wayland-globals                                 # 只读 registry 探针（libwayland-dev 可用时构建）
├── xwayland-mesa                                   # Xwayland 剥离 Mali 环境、走 Mesa
└── server-egl/                                     # libEGL/libgbm/libGLESv2/libwayland-egl
                                                    # 指向 ../libmali.so.0.23.0
/etc/OpenCL/vendors/mali_OpenCL.icd
/etc/vulkan/icd.d/mali_icd.aarch64.json
```

## 常用环境变量

| 变量 | 作用 |
|---|---|
| `GXDE_M900_TLPM`（`off` / `auto` / `058` / `059` / `on`） | TLPM（模糊/圆角/透明）布局覆盖；默认 off |
| `MALI_SHIM_DEBUG=1` | 打开 shim 调试日志 |
| `FLAKEWM_DONOT_BROADCAST_TLPM=TRUE` | 关闭 TLPM 广播（启动器在 DTK 混装时自动设置） |

## 排障

| 现象 | 先看 |
|---|---|
| 登录后黑屏、没有壁纸/任务栏 | TLPM 布局混装；可用 `GXDE_M900_TLPM=auto` 或 `058`/`059` 强制 |
| 窗口没有模糊/圆角 | M900 默认关闭 TLPM 广播（Mali 半透明渲染问题），可用 `GXDE_M900_TLPM=on` 尝试 |
| Qt 应用起不来/白屏 | `MALI_SHIM_DEBUG=1` 看 EGL 回退；检查 `/usr/local/bin` 劫持 |
| Firefox WebGL / OBS 打不开 | libmali 只有 GLES，桌面 GL 走系统 Mesa；见 `/usr/local/bin` 劫持 |
| 掉回 llvmpipe / 软件渲染 | 跑 `gxde-pangu-m900-verify`，重点看合成器 maps 与 `eglinfo` |
| 新装 GPU 应用缺符号退出 | `tools/audit-symbols.sh` 查 `gbm_*`/`egl*` 符号差集 |

## 单应用绕过

个别应用不适合 Mali 环境（需要桌面 GL 或自带 EGL 探测），可以只给这一个进程剥离会话环境：

```bash
LD_PRELOAD= LD_LIBRARY_PATH= some-app
```

需要同时禁用 Vulkan ICD 时再加：

```bash
VK_ICD_FILENAMES=/dev/null VK_DRIVER_FILES=/dev/null some-app
```

## 卸载 / 回退

```bash
sudo apt remove gxde-pangu-m900-gpu-compat
```

`/usr/local/bin` 劫持与 verify 工具会一起移除；`debian/postrm` 会把 gxdm 默认会话
改回系统默认 flakewm（或 gxde-wlcom）。

## License

本仓库原创代码、脚本与文档采用 GPL-3+。`mali_compat_shim.c` 中部分 EGL 兼容
逻辑移植自 gxde-hisi-9000c-gpu-compat / maleoon910-wayland-compat（MIT），
归属与许可证文本见 [debian/copyright](debian/copyright)。厂商 `libmali.so.0.23.0`
为专有二进制，见 copyright 中的说明。
