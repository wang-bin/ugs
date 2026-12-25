/*
 * Copyright (c) 2016-2026 WangBin <wbsecg1 at gmail.com>
 * AI participated
 * This file is part of UGS (Universal Graphics Surface)
 * Source code: https://github.com/wang-bin/ugs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include "ugs/PlatformSurface.h"
#include "base/mpsc_fifo.h"
#include <atomic>
#include <mutex>
#include <utility>
#if (__APPLE__+0)
# include <TargetConditionals.h> // TARGET_OS_IPHONE/OSX
#endif
using namespace std;

UGS_NS_BEGIN
extern PlatformSurface* create_android_surface();
extern PlatformSurface* create_uikit_surface();
extern PlatformSurface* create_cocoa_surface();
extern PlatformSurface* create_wfc(void*);
extern PlatformSurface* create_rpi_surface(void*);
extern PlatformSurface* create_x11_surface(void*);
extern PlatformSurface* create_win32_surface(void*);
extern PlatformSurface* create_winrt_surface();
extern PlatformSurface* create_wayland_surface(void*);
extern PlatformSurface* create_gbm_surface(void*);
extern PlatformSurface* create_malifb_surface(void*);
typedef PlatformSurface* (*surface_creator)(void*);

// TODO: print what is creating
PlatformSurface* PlatformSurface::create(void* handle, Type type)
{
    // android, ios and winrt surface does not create native handle internally, so do not check nativeHandle()
#ifdef __ANDROID__
    return create_android_surface();
#elif (TARGET_OS_IPHONE+0)
    return create_uikit_surface();
#elif defined(UGS_OS_WINRT)
    return create_winrt_surface();
#endif
    // for implemented surfaces which are not dummy(wrapper) of native surfaces, return the dummy wrapper surface
    if (handle
#if (_WIN32+0) || (TARGET_OS_OSX+0) // Win32Surface/CocoaSurface supports foreign window, others(gbm, wl, x11) are not implemented
     && type != Type::Default
#endif
     )
        return new PlatformSurface(type);
#ifdef HAVE_WAYLAND
    if (type == Type::Wayland)
        return create_wayland_surface(handle);
#endif
#ifdef HAVE_X11
    if (type == Type::X11)
        return create_x11_surface(handle);
#endif
#ifdef HAVE_GBM
    if (type == Type::GBM)
        return create_gbm_surface(handle);
#endif
#if (TARGET_OS_OSX+0)
    return create_cocoa_surface();
#endif
    // fallback to platform default surface
    // TODO: set order by user
    const auto cs = std::initializer_list<surface_creator> { // vs2013 does not support {}, but explicit std::initializer_list<surface_creator>{} is a temp object
#if defined(_WIN32) && !defined(UGS_OS_WINRT)
        create_win32_surface,
#elif defined(OS_RPI)
        //create_wfc,
        create_rpi_surface,
#endif
#if defined(__arm__) && defined(__linux__)
        create_malifb_surface, // accelerated fbdev is preferred over x11
#endif // defined(__arm__) && defined(__linux__)
// APPLE, Cygwin can support X11, but that's not the platform default, i.e. Type::Default
#if (HAVE_X11+0) && defined(__gnu_linux__) && !defined(ANDROID)
        create_x11_surface,
#endif
#if (HAVE_WAYLAND+0)
        create_wayland_surface,
#endif
#if (HAVE_GBM+0)
        create_gbm_surface,
#endif
    };
    for (auto create_win : cs) { // TODO: how to avoid crash if create error?
        PlatformSurface* pw = create_win(handle);
        if (pw && (pw->nativeHandle() || handle))
            return pw;
        delete pw;
    }
    return new PlatformSurface(type);
}

class PlatformSurface::Private
{
public:
    bool closed = false;
    PlatformSurface::Type type = PlatformSurface::Type::Default;
    atomic<void*> native_handle{nullptr};
    atomic<uint64_t> generation{0};
// A handle change may itself post resize events, so keep it separate from event_mtx.
    mutex handle_mtx;
    std::function<void(void*)> handle_cb = nullptr;
    std::function<void()> cb = nullptr;
    mpsc_fifo<PlatformSurface::Event> events;
    mutex event_mtx;
};

PlatformSurface::PlatformSurface(Type type)
    : d(new Private())
{
    d->type = type;
}

PlatformSurface::~PlatformSurface()
{
    delete d;
}

PlatformSurface::Type PlatformSurface::type() const
{
    return d->type;
}

void PlatformSurface::resetNativeHandle(void* handle)
{
    const scoped_lock lock(d->handle_mtx);
    const auto old = d->native_handle.load(memory_order::relaxed);
    if (old == handle) // TODO: no check, used to check resize in callback
        return;
// Invalidate pending creation even when the same handle is about to be reattached.
    const auto generation = ++d->generation;
    d->native_handle.store(handle, memory_order::release);
    // NativeHandleEvent must be posted after nativeHandleForGL is valid, before resize
    if (d->handle_cb)
        d->handle_cb(old);
    Event e;
    e.type = Event::NativeHandle;
    e.handle = {old, handle, generation};
    pushEvent(std::move(e));
    if (!handle)
        return;
    int w = 0, h = 0;
    if (size(&w, &h))
        PlatformSurface::resize(w, h);
}

void PlatformSurface::resetContext(void* handle)
{
    const scoped_lock lock(d->handle_mtx);
    if (!handle || handle != nativeHandle())
        return;
// Reuse the handle event without replacing the native window or its observers.
    Event e;
    e.type = Event::NativeHandle;
    e.handle = {handle, handle, ++d->generation};
    pushEvent(std::move(e));
}

void PlatformSurface::setNativeHandleChangeCallback(const function<void(void*)>& cb)
{
    d->handle_cb = cb;
}

void* PlatformSurface::nativeHandle() const
{
    return d->native_handle.load(memory_order::acquire);
}

uint64_t PlatformSurface::nativeHandleGeneration() const
{
    return d->generation.load(memory_order::acquire);
}

void PlatformSurface::setEventCallback(const function<void()>& cb)
{
    const scoped_lock lock(d->event_mtx);
    d->cb = cb;
}

void PlatformSurface::resize(int w, int h)
{
    Event e;
    e.type = Event::Resize;
    e.size = {w, h};
    pushEvent(std::move(e));
}

void PlatformSurface::close()
{
    function<void()> cb;
    {
        const scoped_lock lock(d->event_mtx);
        if (std::exchange(d->closed, true))
            return;
        ++d->generation;
        d->events.push(Event{Event::Close});
        cb = d->cb;
    }
    if (cb)
        cb();
}

bool PlatformSurface::popEvent(Event &e)
{
    // SPSC is enough if events are generated in consumer thread(Produce/Consume is ordered) and at most 1 another thread
    // but processEvents() is also called in RenderLoop.waitForStopped(), so MPSC is require
    processEvents();
    return d->events.pop(&e);
}

void PlatformSurface::pushEvent(Event&& e)
{
    function<void()> cb;
    {
        const scoped_lock lock(d->event_mtx);
        if (d->closed) // no pending events for closed surface
            return;
        d->events.push(std::move(e));
        cb = d->cb;
    }
    // TODO: user listeners
    if (cb)
        cb();
}
UGS_NS_END
