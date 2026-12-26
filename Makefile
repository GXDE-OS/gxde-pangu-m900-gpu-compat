# gxde-pangu-m900-gpu-compat
#
# 构建 LD_PRELOAD shim（libmali_compat_shim.so）和只读的 Wayland 探针
# （wayland-globals，给 gxde-pangu-m900-verify 用；需要 libwayland-dev，
#  头文件不存在时自动跳过）。
#
# 常用目标:
#   make            构建 src/.../libmali_compat_shim.so 与 build/wayland-globals
#   make check      静态符号自检 + 无 GPU 的 gbm_format_get_name 冒烟测试
#   make clean      清理构建产物（不删 debian/ 下的打包产物）
#
# 打包时 debian/rules 会调用 $(MAKE)，dpkg-buildflags 的 CFLAGS/CPPFLAGS
# 会通过环境传入；这里的 += 只是补充硬化选项，不会覆盖环境值。

CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -fPIC -fstack-protector-strong \
          -fno-omit-frame-pointer
ifeq ($(findstring _FORTIFY_SOURCE,$(CPPFLAGS) $(CFLAGS)),)
CFLAGS += -D_FORTIFY_SOURCE=2
endif
LDFLAGS ?=

SHIM_SRC := src/usr/lib/gxde-pangu-m900-gpu-compat/mali_compat_shim.c
SHIM     := src/usr/lib/gxde-pangu-m900-gpu-compat/libmali_compat_shim.so
BUILD_DIR ?= build
GLOBALS  := $(BUILD_DIR)/wayland-globals

SHIM_LDFLAGS := -shared -Wl,-z,relro -Wl,-z,now \
                -Wl,-soname,libmali_compat_shim.so

HAVE_WAYLAND_H := $(shell test -f /usr/include/wayland-client.h && echo 1)
ifeq ($(HAVE_WAYLAND_H),1)
ALL_TARGETS := $(SHIM) $(GLOBALS)
else
ALL_TARGETS := $(SHIM)
endif

all: $(ALL_TARGETS)

$(SHIM): $(SHIM_SRC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SHIM_LDFLAGS) $(LDFLAGS) -o $@ $< -ldl

$(GLOBALS): tools/wayland-globals.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -lwayland-client

$(BUILD_DIR):
	mkdir -p $@

check: all
	tools/shim-selftest.sh $(SHIM)

clean:
	rm -f $(SHIM)
	rm -rf $(BUILD_DIR)

distclean: clean
	rm -f ../gxde-pangu-m900-gpu-compat_*.deb

.PHONY: all check clean distclean
