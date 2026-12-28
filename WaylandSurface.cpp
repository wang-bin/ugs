/*
 * Copyright (c) 2017-2026 WangBin <wbsecg1 at gmail.com>
 * AI participated
 * Universal Graphics Surface
 * Source code: https://github.com/wang-bin/ugs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "WaylandSurface.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <poll.h>
#include <cstring>
#include <iostream>
#include <linux/input-event-codes.h>

using namespace std;
UGS_NS_BEGIN
namespace {
// Registry and compositor have no server-side destroy request. Keep them with the
// connection used by UGL's shared EGL roots, independent of any window's lifetime.
template<class T>
T* on_queue(T* proxy, wl_event_queue* queue)
{
    auto* wrapper = static_cast<T*>(wl_proxy_create_wrapper(proxy));
    if (wrapper)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    return wrapper;
}

struct Connection {
    mutex lock;
    wl_display* display = nullptr;
    wl_event_queue* queue = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shell* shell = nullptr;
    uint32_t wm_name = 0, wm_version = 0, seat_name = 0;

    void connect() {
        if (display)
            return;
        display = wl_display_connect(nullptr);
        if (!display)
            return;
        queue = wl_display_create_queue(display);
        if (!queue)
            return;
        auto* wrapper = on_queue(display, queue);
        if (!wrapper)
            return;
        registry = wl_display_get_registry(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        if (!registry)
            return;
        static const wl_registry_listener listener = {
            [](void* data, wl_registry* reg, uint32_t name, const char* interface, uint32_t version) {
                auto& c = *static_cast<Connection*>(data);
                if (!strcmp(interface, wl_compositor_interface.name) && !c.compositor) {
                    c.compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 1));
                } else if (!strcmp(interface, xdg_wm_base_interface.name)) {
                    c.wm_name = name;
                    c.wm_version = min(version, static_cast<uint32_t>(xdg_wm_base_interface.version));
                } else if (!strcmp(interface, wl_shell_interface.name) && !c.shell) {
                    c.shell = static_cast<wl_shell*>(wl_registry_bind(reg, name, &wl_shell_interface, 1));
                } else if (!strcmp(interface, wl_seat_interface.name) && !c.seat_name && version >= 5) {
// Older seats cannot be released. Dragging is optional.
                    c.seat_name = name;
                }
            },
            [](void* data, wl_registry*, uint32_t name) {
                auto& c = *static_cast<Connection*>(data);
                if (name == c.wm_name)
                    c.wm_name = 0;
                if (name == c.seat_name)
                    c.seat_name = 0;
            },
        };
        wl_registry_add_listener(registry, &listener, this);
        if (wl_display_roundtrip_queue(display, queue) < 0)
            compositor = nullptr;
    }
};

Connection& connection()
{
    static Connection c;
    return c;
}
}

WaylandSurface::WaylandSurface() : PlatformSurface(Type::Wayland)
{
    auto& c = connection();
    {
        const scoped_lock lock(c.lock);
        c.connect();
        if (!c.compositor || wl_display_get_error(c.display) || wl_display_dispatch_queue_pending(c.display, c.queue) < 0)
            return;
        display_ = c.display;
        queue_ = wl_display_create_queue(display_);
        if (!queue_)
            return;
        auto* compositor = on_queue(c.compositor, queue_);
        if (!compositor)
            return;
        surface_ = wl_compositor_create_surface(compositor);
        wl_proxy_wrapper_destroy(compositor);
        if (!surface_)
            return;
        if (c.wm_name) {
            auto* registry = on_queue(c.registry, queue_);
            if (!registry)
                return;
            shell_.xdg.wm = static_cast<xdg_wm_base*>(wl_registry_bind(registry, c.wm_name, &xdg_wm_base_interface, c.wm_version));
            if (c.seat_name)
                seat_ = static_cast<wl_seat*>(wl_registry_bind(registry, c.seat_name, &wl_seat_interface, 5));
            wl_proxy_wrapper_destroy(registry);
        } else if (c.shell) {
            auto* shell = on_queue(c.shell, queue_);
            if (!shell)
                return;
            init_wl_shell(shell);
            wl_proxy_wrapper_destroy(shell);
        }
    }
    if (shell_.xdg.wm) {
        init_xdg_shell();
        if (!shell_.xdg.toplevel)
            return;
        if (seat_)
            init_pointer();
        wl_surface_commit(surface_);
        configured_ = wait_for_configure();
    } else if (shell_.wl.surface) {
        configured_ = wl_display_roundtrip_queue(display_, queue_) >= 0;
    }
}

bool WaylandSurface::wait_for_configure()
{
    using namespace chrono;
    const auto deadline = steady_clock::now() + seconds(5);
    while (wl_display_dispatch_queue_pending(display_, queue_) >= 0) {
        if (configured_)
            return !wl_display_get_error(display_);
        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        if (remaining.count() <= 0)
            break;
        if (wl_display_prepare_read_queue(display_, queue_) < 0)
            continue; // Another reader queued events. Dispatch before polling again.
        pollfd fd{wl_display_get_fd(display_), POLLIN, 0};
        if (wl_display_flush(display_) < 0) {
            if (errno != EAGAIN) {
                wl_display_cancel_read(display_);
                break;
            }
            fd.events |= POLLOUT;
        }
        const int ready = poll(&fd, 1, static_cast<int>(remaining.count()));
        const int poll_error = ready < 0 ? errno : 0;
        if (ready > 0 && (fd.revents & POLLIN)) {
            if (wl_display_read_events(display_) < 0)
                break;
        } else {
            wl_display_cancel_read(display_);
            if (poll_error == EINTR)
                continue;
            if (ready <= 0 || !(fd.revents & POLLOUT))
                break;
        }
    }
    return false;
}

void WaylandSurface::init_wl_shell(wl_shell* shell)
{
    shell_.wl.surface = wl_shell_get_shell_surface(shell, surface_);
    if (!shell_.wl.surface)
        return;
    static const wl_shell_surface_listener ss_listener = {&shell_surface_ping, &shell_surface_configure, &shell_surface_popup_done};
    wl_shell_surface_add_listener(shell_.wl.surface, &ss_listener, this);
    wl_shell_surface_set_toplevel(shell_.wl.surface);
    wl_shell_surface_set_class(shell_.wl.surface, "WaylandSurface");
}

void WaylandSurface::init_xdg_shell()
{
    {
        static const xdg_wm_base_listener listener = {
            .ping = [](void *data, xdg_wm_base *wm_base, uint32_t serial) {
                //clog << "wayland xdg ping " << serial << endl;
                xdg_wm_base_pong(wm_base, serial);
            },
        };
        xdg_wm_base_add_listener(shell_.xdg.wm, &listener, this);
    }
    shell_.xdg.surface = xdg_wm_base_get_xdg_surface(shell_.xdg.wm, surface_);
    if (!shell_.xdg.surface)
        return;
    {
        static const xdg_surface_listener listener = {
            .configure = [](void *data, xdg_surface *surface, uint32_t serial) {
                xdg_surface_ack_configure(surface, serial);
                static_cast<WaylandSurface*>(data)->configured_ = true;
            },
        };
        xdg_surface_add_listener(shell_.xdg.surface, &listener, this);
    }
    shell_.xdg.toplevel = xdg_surface_get_toplevel(shell_.xdg.surface);
    if (!shell_.xdg.toplevel)
        return;
    {
        static const xdg_toplevel_listener listener = {
            .configure = [](void *data, xdg_toplevel *toplevel, int32_t width, int32_t height, wl_array *states) {
                clog << "wayland xdg_toplevel_listener.configure " << width << "x" << height << endl;
                auto ww = static_cast<WaylandSurface*>(data);
                if (width > 0 || height > 0)
                    ww->resize(width, height);
            },
            .close = [](void *data, xdg_toplevel *toplevel) {
                clog << "wayland xdg_toplevel_listener.close " << endl;
                auto ww = static_cast<WaylandSurface*>(data);
                ww->close();
            },
            .configure_bounds = [](void *data, xdg_toplevel *toplevel, int32_t width, int32_t height) {
                clog << "wayland xdg_toplevel_listener.configure_bounds " << width << "x" << height << endl;
            },
            .wm_capabilities = [](void *data, xdg_toplevel *toplevel, wl_array *capabilities) {
            },
        };
// listener functions can not be null!(abort listener function for opcode 3 of xdg_toplevel is NULL)
        xdg_toplevel_add_listener(shell_.xdg.toplevel, &listener, this);
    }
}

WaylandSurface::~WaylandSurface()
{
    if (pointer_)
        wl_pointer_release(pointer_);
    if (seat_)
        wl_seat_release(seat_);
    if (shell_.wl.surface)
        wl_shell_surface_destroy(shell_.wl.surface);
    if (shell_.xdg.toplevel)
        xdg_toplevel_destroy(shell_.xdg.toplevel);
    if (shell_.xdg.surface)
        xdg_surface_destroy(shell_.xdg.surface);
    if (shell_.xdg.wm)
        xdg_wm_base_destroy(shell_.xdg.wm);
    if (surface_)
        wl_surface_destroy(surface_);
    if (queue_) {
        wl_event_queue_destroy(queue_);
        wl_display_flush(display_);
    }
}

bool WaylandSurface::size(int* w, int* h) const
{
    if (w)
        *w = w_;
    if (h)
        *h = h_;
    return true;
}

void WaylandSurface::resize(int w, int h)
{
// Initial configure runs in the base constructor, before the EGL window exists.
    if (w > 0)
        w_ = w;
    if (h > 0)
        h_ = h;
    PlatformSurface::resize(w_, h_);
}

void WaylandSurface::processEvents()
{
    if (!configured_)
        return;
// EGL may stop reading while playback is paused. A read feeds all queues on
// the display and may wait for other readers, so hold neither dispatch lock.
    if (wl_display_prepare_read_queue(display_, queue_) == 0) {
        pollfd fd{wl_display_get_fd(display_), POLLIN, 0};
        if (poll(&fd, 1, 0) > 0 && (fd.revents & POLLIN))
            wl_display_read_events(display_);
        else
            wl_display_cancel_read(display_);
    }
// If preparation failed because events were already queued, dispatch them now.
    auto& c = connection();
    {
        const scoped_lock lock(c.lock);
        wl_display_dispatch_queue_pending(display_, c.queue);
    }
    const scoped_lock lock(dispatch_mutex_);
    wl_display_dispatch_queue_pending(display_, queue_);
    wl_display_flush(display_);
}

void WaylandSurface::init_pointer()
{
    static const wl_seat_listener listener = {
        .capabilities = [](void *data, wl_seat *seat, uint32_t cap) {
            auto* ws = static_cast<WaylandSurface*>(data);
            if (!(cap & WL_SEAT_CAPABILITY_POINTER)) {
                if (ws->pointer_)
                    wl_pointer_release(ws->pointer_);
                ws->pointer_ = nullptr;
                ws->pointer_focus_ = false;
                return;
            }
            if (!ws->pointer_) {
                auto pt = wl_seat_get_pointer(seat);
                if (!pt)
                    return;
                ws->pointer_ = pt;
                static const wl_pointer_listener listener = {
                    .enter = [](void *data, wl_pointer *wl_pointer, uint32_t serial, wl_surface *surface, wl_fixed_t surface_x, wl_fixed_t surface_y) {
                        auto* ws = static_cast<WaylandSurface*>(data);
                        ws->pointer_focus_ = surface == ws->surface_;
                    },
                    .leave = [](void *data, wl_pointer *wl_pointer, uint32_t serial, wl_surface *surface) {
                        static_cast<WaylandSurface*>(data)->pointer_focus_ = false;
                    },
                    .motion = [](void *data, wl_pointer *wl_pointer, uint32_t time, wl_fixed_t surface_x, wl_fixed_t surface_y) {},
                    .button = [](void *data, struct wl_pointer *wl_pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
                        auto ws = (WaylandSurface*)data;
                        if (ws->pointer_focus_ && ws->shell_.xdg.toplevel && button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED) {
                            xdg_toplevel_move(ws->shell_.xdg.toplevel, ws->seat_, serial);
                        }
                    },
                    .axis = [](void *data, wl_pointer *wl_pointer, uint32_t time, uint32_t axis, wl_fixed_t value) {},
                    .frame = [](void*, wl_pointer*) {},
                    .axis_source = [](void*, wl_pointer*, uint32_t) {},
                    .axis_stop = [](void*, wl_pointer*, uint32_t, uint32_t) {},
                    .axis_discrete = [](void*, wl_pointer*, uint32_t, int32_t) {},
                };
                wl_pointer_add_listener(pt, &listener, data);
            }
        },
        .name = [](void*, wl_seat*, const char*) {},
    };
    wl_seat_add_listener(seat_, &listener, this);
}

void WaylandSurface::shell_surface_ping(void *data, struct wl_shell_surface *shell_surface, uint32_t serial)
{
    wl_shell_surface_pong(shell_surface, serial);
}

void WaylandSurface::shell_surface_configure(void *data, struct wl_shell_surface *shell_surface, uint32_t edges, int32_t width, int32_t height)
{
    WaylandSurface* ww = static_cast<WaylandSurface*>(data);
//        wl_egl_window_resize(static_cast<wl_egl_window*>(ww->nativeHandle()), width, height, 0, 0);
    if (width > 0 || height > 0)
        ww->resize(width, height);
}

void WaylandSurface::shell_surface_popup_done(void *data, struct wl_shell_surface *shell_surface)
{
}
UGS_NS_END
