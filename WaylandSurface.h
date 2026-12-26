/*
 * Copyright (c) 2017-2026 WangBin <wbsecg1 at gmail.com>
 * AI participated
 * This file is part of UGS (Universal Graphics Surface)
 * Source code: https://github.com/wang-bin/ugs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once
#include "ugs/PlatformSurface.h"
#include <mutex>
extern "C" {
#include <wayland-client.h>
}
// The queue wrappers require libwayland-client >= 1.11. Keep the generated xdg header
// compatible with older clients that lack wl_proxy_marshal_flags (introduced in 1.21).
#include "xdg-shell.h"

UGS_NS_BEGIN
class WaylandSurface : public PlatformSurface
{
public:
    WaylandSurface();
    ~WaylandSurface() override;
    void* nativeResource() const override { return display_;}
    void processEvents() override;
    bool size(int* w, int* h) const override;
    void resize(int w, int h) override;

protected:
    wl_display *display_ = nullptr;
    wl_surface *surface_ = nullptr;
    wl_event_queue* queue_ = nullptr;
    bool configured_ = false;
    int w_ = 1920, h_ = 1080;

private:
// RenderLoop can poll the same surface from its render and wait threads.
    std::mutex dispatch_mutex_;
    bool pointer_focus_ = false;
    void init_pointer();
    bool wait_for_configure();
    wl_pointer* pointer_ = nullptr;
    void init_wl_shell(wl_shell* shell);
    void init_xdg_shell();

    static void shell_surface_ping(void *data, struct wl_shell_surface *s, uint32_t serial);
    static void shell_surface_configure(void *data, struct wl_shell_surface *s, uint32_t edges, int32_t w, int32_t h);
    static void shell_surface_popup_done(void *data, struct wl_shell_surface *s);

    wl_seat* seat_ = nullptr;

    struct {
// wl_shell is deprecated
        struct {
            wl_shell_surface *surface;
        } wl;
        struct {
            xdg_wm_base *wm;
            xdg_surface *surface;
            xdg_toplevel *toplevel;
        } xdg;
    } shell_{};
};
UGS_NS_END
