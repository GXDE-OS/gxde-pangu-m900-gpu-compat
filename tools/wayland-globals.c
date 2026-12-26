/*
 * wayland-globals — list the globals advertised by the running compositor.
 *
 * Installed as part of gxde-pangu-m900-gpu-compat and used by
 * gxde-pangu-m900-verify to check the Wayland protocol globals available
 * in the M900 session (dmabuf, wl_drm, etc.).
 * Reads only; never binds a global.
 */
#include <stdio.h>
#include <stdlib.h>
#include <wayland-client.h>

static void handle_global(void *data, struct wl_registry *registry,
                          uint32_t name, const char *interface,
                          uint32_t version)
{
    (void)data;
    (void)registry;
    (void)name;
    printf("%s\t%u\n", interface, version);
}

static void handle_global_remove(void *data, struct wl_registry *registry,
                                 uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener listener = {
    .global = handle_global,
    .global_remove = handle_global_remove,
};

int main(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    struct wl_registry *registry;

    if (!display) {
        fprintf(stderr, "wayland-globals: cannot connect to compositor "
                "(WAYLAND_DISPLAY/XDG_RUNTIME_DIR?)\n");
        return 1;
    }
    registry = wl_display_get_registry(display);
    if (!registry) {
        wl_display_disconnect(display);
        return 1;
    }
    wl_registry_add_listener(registry, &listener, NULL);
    if (wl_display_roundtrip(display) < 0) {
        fprintf(stderr, "wayland-globals: roundtrip failed\n");
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return 0;
}
