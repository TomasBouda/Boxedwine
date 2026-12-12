/*
 *  Copyright (C) 2026  The BoxedWine Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

// The engine side of the native DirectDraw 7 / Direct3D 7 layer (see d3d7.h).
//
// Objects live in guest memory as an array of vtable pointers, one per interface the object
// answers to; a COM interface pointer is the address of one of those slots. Everything else
// about an object is here. Guest memory comes from the guest's ddraw.dll: when a call needs
// more than the pool holds it returns D3D7_NEED_MEMORY, the stub calls VirtualAlloc through
// bw_provide_memory and repeats the call, so a handler must not change anything before it has
// all the memory it needs.
//
// Render targets are WebGL framebuffers that keep row 0 at the top, as Direct3D does; Flip
// turns the picture over once when it copies the back buffer to the window.

#include "boxedwine.h"
#include "d3d7.h"

#ifdef BOXEDWINE_D3D7
#include <GLES3/gl3.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "knativesystem.h"
#include "kopengl.h"
#include "../x11/x11.h"

namespace {

#define D3D7_INTERFACE(index, name, count)
#define D3D7_METHOD(id, iface, method, argc)
#include "d3d7_methods.h"
#undef D3D7_INTERFACE
#undef D3D7_METHOD

enum : U32 {
#define D3D7_INTERFACE(index, name, count) IF_##name = index,
#define D3D7_METHOD(id, iface, method, argc)
#include "d3d7_methods.h"
#undef D3D7_INTERFACE
#undef D3D7_METHOD
    IF_IUnknown = 8,
};

enum : U32 {
#define D3D7_INTERFACE(index, name, count)
#define D3D7_METHOD(id, iface, method, argc) M_##iface##_##method = id,
#include "d3d7_methods.h"
#undef D3D7_INTERFACE
#undef D3D7_METHOD
};

struct MethodName {
    U32 id;
    const char* iface;
    const char* method;
};

const MethodName methodNames[] = {
#define D3D7_INTERFACE(index, name, count)
#define D3D7_METHOD(id, iface, method, argc) {id, #iface, #method},
#include "d3d7_methods.h"
#undef D3D7_INTERFACE
#undef D3D7_METHOD
};

const char* interfaceNames[] = {"BW", "IDirectDraw", "IDirectDraw7", "IDirectDrawSurface", "IDirectDrawSurface7",
                                "IDirect3D7", "IDirect3DDevice7", "IDirect3DVertexBuffer7", "IUnknown"};

// HRESULTs
const U32 DD_OK = 0;
const U32 E_NOTIMPL_ = 0x80004001;
const U32 E_NOINTERFACE_ = 0x80004002;
const U32 DDERR_INVALIDPARAMS = 0x80070057;
const U32 DDERR_OUTOFMEMORY = 0x8007000E;
const U32 DDERR_INVALIDOBJECT = 0x88760082;
const U32 DDERR_NOTFOUND = 0x887600FF;
const U32 DDERR_NOTFLIPPABLE = 0x88760246;
const U32 DDERR_GENERIC = 0x80004005;

// DDSURFACEDESC(2)
const U32 DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PITCH = 0x8, DDSD_BACKBUFFERCOUNT = 0x20,
          DDSD_PIXELFORMAT = 0x1000, DDSD_MIPMAPCOUNT = 0x20000;
const U32 DDSCAPS_BACKBUFFER = 0x4, DDSCAPS_COMPLEX = 0x8, DDSCAPS_FLIP = 0x10, DDSCAPS_FRONTBUFFER = 0x20,
          DDSCAPS_PRIMARYSURFACE = 0x200, DDSCAPS_SYSTEMMEMORY = 0x800, DDSCAPS_3DDEVICE = 0x2000,
          DDSCAPS_VIDEOMEMORY = 0x4000, DDSCAPS_LOCALVIDMEM = 0x10000000;
const U32 DDPF_RGB = 0x40;
const U32 DDBLT_COLORFILL = 0x400;

const U32 SD_FLAGS = 4, SD_HEIGHT = 8, SD_WIDTH = 12, SD_PITCH = 16, SD_BACKBUFFERCOUNT = 20, SD_MIPMAPCOUNT = 24,
          SD_SURFACE = 36, SD_PIXELFORMAT = 72, SD_CAPS = 104, SD_CAPS2 = 108;
const U32 SD1_SIZE = 108, SD2_SIZE = 124;
const U32 FX_FILLCOLOR = 80;

struct PixelFormat {
    U32 flags = DDPF_RGB;
    U32 bits = 32;
    U32 r = 0xff0000, g = 0xff00, b = 0xff, a = 0;
};

struct Object;

struct Slot {
    Object* object;
    U32 iface;
};

struct Object {
    U32 guest = 0;             // the address of the first interface slot
    std::vector<U32> ifaces;   // the interface each slot answers to
    U32 refs = 1;
    virtual ~Object() {}
    U32 slotOf(U32 iface) const {
        for (U32 i = 0; i < ifaces.size(); i++) {
            if (ifaces[i] == iface) {
                return guest + 4 * i;
            }
        }
        return 0;
    }
};

struct Surface;

struct DDraw : Object {
    U32 hwnd = 0;
    U32 xwindow = 0;
    U32 coopFlags = 0;
    U32 width = 800, height = 600, bpp = 32;
};

struct Surface : Object {
    DDraw* ddraw = nullptr;
    U32 width = 0, height = 0, pitch = 0;
    U32 caps = 0, caps2 = 0;
    PixelFormat format;
    Surface* attached = nullptr;   // the next surface of a flip chain
    bool chainOwner = false;       // releases the surfaces attached to it
    GLuint texture = 0, framebuffer = 0;
};

struct Chunk {
    U32 base, size, used;
};

struct State {
    std::recursive_mutex mutex;
    U32 vtables[8] = {};
    std::unordered_map<U32, Slot> slots;   // interface pointer -> object
    std::vector<Chunk> chunks;
    std::unordered_map<U32, U32> requests;  // thread id -> bytes asked for
    std::unordered_set<U32> failedThreads;
    std::unordered_set<U32> reported;
    U32 glThread = 0;
    U32 glContext = 0;
    XWindowPtr window;
};

State& state() {
    static State s;
    return s;
}

const MethodName* methodName(U32 id) {
    for (const MethodName& m : methodNames) {
        if (m.id == id) {
            return &m;
        }
    }
    return nullptr;
}

#define ARG(n) cpu->peek32(n)

// Guest memory ------------------------------------------------------------------------------

U32 guestAlloc(CPU* cpu, U32 size, U32 align = 16) {
    State& s = state();
    for (Chunk& c : s.chunks) {
        U32 start = (c.base + c.used + align - 1) & ~(align - 1);
        if (start + size <= c.base + c.size) {
            c.used = start + size - c.base;
            return start;
        }
    }
    return 0;
}

bool haveRoom(U32 size) {
    for (const Chunk& c : state().chunks) {
        if (c.size - c.used >= size + 16) {
            return true;
        }
    }
    return false;
}

// Returns the value for EAX when guestAlloc failed: ask the guest for memory, or give up.
U32 needMemory(CPU* cpu, U32 size) {
    State& s = state();
    U32 thread = cpu->thread->id;
    if (s.failedThreads.erase(thread)) {
        return DDERR_OUTOFMEMORY;
    }
    U32 chunk = std::max<U32>(size + 64, 1024 * 1024);
    s.requests[thread] = (chunk + 0xffff) & ~0xffffu;
    return D3D7_NEED_MEMORY;
}

// Objects -----------------------------------------------------------------------------------

// Places an object in guest memory with one vtable per interface. False: no memory yet.
bool place(CPU* cpu, Object* object, std::initializer_list<U32> ifaces) {
    U32 guest = guestAlloc(cpu, 4 * (U32)ifaces.size(), 4);
    if (!guest) {
        return false;
    }
    State& s = state();
    object->guest = guest;
    object->ifaces.assign(ifaces.begin(), ifaces.end());
    for (U32 i = 0; i < object->ifaces.size(); i++) {
        cpu->memory->writed(guest + 4 * i, s.vtables[object->ifaces[i]]);
        s.slots[guest + 4 * i] = {object, object->ifaces[i]};
    }
    return true;
}

template <typename T>
T* lookup(U32 iface) {
    State& s = state();
    auto it = s.slots.find(iface);
    if (it == s.slots.end()) {
        return nullptr;
    }
    return dynamic_cast<T*>(it->second.object);
}

U32 interfaceOf(U32 iface) {
    auto it = state().slots.find(iface);
    return it == state().slots.end() ? 0 : it->second.iface;
}

void releaseGL(Surface* surface) {
    if (surface->framebuffer) {
        glDeleteFramebuffers(1, &surface->framebuffer);
    }
    if (surface->texture) {
        glDeleteTextures(1, &surface->texture);
    }
    surface->framebuffer = 0;
    surface->texture = 0;
}

void destroy(Object* object) {
    State& s = state();
    for (U32 i = 0; i < object->ifaces.size(); i++) {
        s.slots.erase(object->guest + 4 * i);
    }
    if (Surface* surface = dynamic_cast<Surface*>(object)) {
        // TODO: the GL objects belong to the GL thread; the guest memory is not reused yet.
        releaseGL(surface);
        if (surface->chainOwner) {
            Surface* next = surface->attached;
            while (next && next != surface) {
                Surface* after = next->attached;
                next->attached = nullptr;
                if (--next->refs == 0) {
                    destroy(next);
                }
                next = after;
            }
        }
    }
    delete object;
}

// GL ----------------------------------------------------------------------------------------

// Makes this thread's WebGL 2 context current on the window the game handed to
// SetCooperativeLevel, the way glXCreateWindow + glXCreateContextAttribsARB + glXMakeCurrent do.
bool ensureGL(CPU* cpu, DDraw* ddraw) {
    State& s = state();
    KThread* thread = cpu->thread;
    if (s.glContext) {
        if (s.glThread != thread->id) {
            klog_fmt("d3d7: GL call from thread %d, the context belongs to thread %d", thread->id, s.glThread);
            return false;
        }
        return true;
    }
    if (!ddraw || !ddraw->xwindow) {
        klog("d3d7: no window yet (SetCooperativeLevel)");
        return false;
    }
    XServer* server = XServer::getServer();
    XWindowPtr window = server->getWindow(ddraw->xwindow);
    if (!window) {
        klog_fmt("d3d7: X window %x not found", ddraw->xwindow);
        return false;
    }
    CLXFBConfigPtr config;
    server->iterateFbConfigs([&config](const CLXFBConfigPtr& c) {
        if (c->glPixelFormat && c->depth >= 24) {
            config = c;
            return false;
        }
        return true;
    });
    if (!config) {
        klog("d3d7: no GL frame buffer configuration");
        return false;
    }
    KOpenGLPtr gl = KNativeSystem::getOpenGL();
    window->isOpenGL = true;
    gl->glCreateWindow(thread, window, config);
    U32 context = gl->glCreateContext(thread, config->glPixelFormat, 3, 0, 0, 0, 0);
    if (!context || !gl->glMakeCurrent(thread, window, context)) {
        klog("d3d7: could not create the WebGL context");
        return false;
    }
    thread->currentContext = context;
    thread->currentDrawable = window->id;
    thread->currentReadDrawable = window->id;
    s.glContext = context;
    s.glThread = thread->id;
    s.window = window;
    klog_fmt("d3d7: WebGL context %d on thread %d, window %x %dx%d: %s", context, thread->id, window->id,
             window->width(), window->height(), (const char*)glGetString(GL_VERSION));
    return true;
}

bool ensureFramebuffer(Surface* surface) {
    if (surface->framebuffer) {
        return true;
    }
    glGenTextures(1, &surface->texture);
    glBindTexture(GL_TEXTURE_2D, surface->texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, surface->width, surface->height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &surface->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, surface->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface->texture, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        klog_fmt("d3d7: framebuffer %dx%d incomplete: %x", surface->width, surface->height, status);
        return false;
    }
    return true;
}

float channel(U32 colour, U32 mask) {
    if (!mask) {
        return 1.0f;
    }
    U32 shift = 0;
    while (!(mask & (1u << shift))) {
        shift++;
    }
    return (float)((colour & mask) >> shift) / (float)(mask >> shift);
}

// Surface descriptions ----------------------------------------------------------------------

void readPixelFormat(CPU* cpu, U32 address, PixelFormat& f) {
    f.flags = cpu->memory->readd(address + 4);
    f.bits = cpu->memory->readd(address + 12);
    f.r = cpu->memory->readd(address + 16);
    f.g = cpu->memory->readd(address + 20);
    f.b = cpu->memory->readd(address + 24);
    f.a = cpu->memory->readd(address + 28);
}

void writePixelFormat(CPU* cpu, U32 address, const PixelFormat& f) {
    cpu->memory->writed(address, 32);
    cpu->memory->writed(address + 4, f.flags);
    cpu->memory->writed(address + 8, 0);
    cpu->memory->writed(address + 12, f.bits);
    cpu->memory->writed(address + 16, f.r);
    cpu->memory->writed(address + 20, f.g);
    cpu->memory->writed(address + 24, f.b);
    cpu->memory->writed(address + 28, f.a);
}

PixelFormat displayFormat(DDraw* ddraw) {
    PixelFormat f;
    if (ddraw->bpp == 16) {
        f.bits = 16;
        f.r = 0xf800;
        f.g = 0x7e0;
        f.b = 0x1f;
    }
    return f;
}

void writeSurfaceDesc(CPU* cpu, U32 address, Surface* surface, bool v7) {
    U32 size = v7 ? SD2_SIZE : SD1_SIZE;
    cpu->memory->memset(address, 0, size);
    cpu->memory->writed(address, size);
    cpu->memory->writed(address + SD_FLAGS, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT);
    cpu->memory->writed(address + SD_HEIGHT, surface->height);
    cpu->memory->writed(address + SD_WIDTH, surface->width);
    cpu->memory->writed(address + SD_PITCH, surface->pitch);
    writePixelFormat(cpu, address + SD_PIXELFORMAT, surface->format);
    cpu->memory->writed(address + SD_CAPS, surface->caps);
    if (v7) {
        cpu->memory->writed(address + SD_CAPS2, surface->caps2);
    }
}

// Handlers ----------------------------------------------------------------------------------

U32 notImplemented(U32 id) {
    State& s = state();
    if (s.reported.insert(id).second) {
        const MethodName* m = methodName(id);
        klog_fmt("d3d7: %s::%s not implemented", m ? m->iface : "?", m ? m->method : "?");
    }
    return E_NOTIMPL_;
}

U32 queryInterface(CPU* cpu, U32 iface, U32 wanted, U32 out) {
    auto it = state().slots.find(iface);
    if (it == state().slots.end() || !out) {
        return DDERR_INVALIDPARAMS;
    }
    Object* object = it->second.object;
    U32 result = wanted == IF_IUnknown ? object->guest : object->slotOf(wanted);
    if (!result) {
        klog_fmt("d3d7: QueryInterface %s -> %s not supported", interfaceNames[it->second.iface],
                 wanted < 9 ? interfaceNames[wanted] : "?");
        cpu->memory->writed(out, 0);
        return E_NOINTERFACE_;
    }
    object->refs++;
    cpu->memory->writed(out, result);
    return DD_OK;
}

U32 directDrawCreate(CPU* cpu, U32 out, U32 iid) {
    if (iid != IF_IDirectDraw && iid != IF_IDirectDraw7) {
        klog_fmt("d3d7: DirectDrawCreateEx for interface %d", iid);
        return E_NOINTERFACE_;
    }
    DDraw* ddraw = new DDraw();
    if (!place(cpu, ddraw, {IF_IDirectDraw, IF_IDirectDraw7, IF_IDirect3D7})) {
        delete ddraw;
        return needMemory(cpu, 64);
    }
    cpu->memory->writed(out, ddraw->slotOf(iid));
    return DD_OK;
}

U32 createSurface(CPU* cpu, DDraw* ddraw, bool v7, U32 desc, U32 out) {
    if (!desc || !out) {
        return DDERR_INVALIDPARAMS;
    }
    U32 flags = cpu->memory->readd(desc + SD_FLAGS);
    U32 caps = (flags & DDSD_CAPS) ? cpu->memory->readd(desc + SD_CAPS) : 0;
    U32 caps2 = (v7 && (flags & DDSD_CAPS)) ? cpu->memory->readd(desc + SD_CAPS2) : 0;
    U32 backBuffers = (flags & DDSD_BACKBUFFERCOUNT) ? cpu->memory->readd(desc + SD_BACKBUFFERCOUNT) : 0;
    U32 width = (flags & DDSD_WIDTH) ? cpu->memory->readd(desc + SD_WIDTH) : 0;
    U32 height = (flags & DDSD_HEIGHT) ? cpu->memory->readd(desc + SD_HEIGHT) : 0;
    PixelFormat format = displayFormat(ddraw);
    if (flags & DDSD_PIXELFORMAT) {
        readPixelFormat(cpu, desc + SD_PIXELFORMAT, format);
    }
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        width = ddraw->width;
        height = ddraw->height;
        format = displayFormat(ddraw);
    }
    if (!width || !height) {
        klog_fmt("d3d7: CreateSurface without a size, flags %x caps %x", flags, caps);
        return DDERR_INVALIDPARAMS;
    }
    if ((flags & DDSD_MIPMAPCOUNT) || !(caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_3DDEVICE | DDSCAPS_BACKBUFFER))) {
        // TODO: textures, mip chains, off-screen surfaces and their memory.
        klog_fmt("d3d7: CreateSurface %dx%d caps %x caps2 %x not implemented yet", width, height, caps, caps2);
        return notImplemented(v7 ? M_IDirectDraw7_CreateSurface : M_IDirectDraw_CreateSurface);
    }
    U32 count = 1 + ((caps & DDSCAPS_FLIP) ? backBuffers : 0);
    if (!haveRoom(16 * count)) {
        // Ask once for room for the whole chain, so it is never left half made.
        return needMemory(cpu, 16 * count);
    }
    U32 surfaceIface = v7 ? IF_IDirectDrawSurface7 : IF_IDirectDrawSurface;
    std::vector<Surface*> chain;
    for (U32 i = 0; i < count; i++) {
        Surface* surface = new Surface();
        surface->ddraw = ddraw;
        surface->width = width;
        surface->height = height;
        surface->format = format;
        surface->pitch = ((width * format.bits / 8) + 3) & ~3u;
        surface->caps = caps | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
        surface->caps2 = caps2;
        if (i > 0) {
            surface->caps &= ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER);
            surface->caps |= i == 1 ? DDSCAPS_BACKBUFFER : 0;
        } else if (count > 1) {
            surface->caps |= DDSCAPS_FRONTBUFFER;
        }
        if (!place(cpu, surface, {IF_IDirectDrawSurface, IF_IDirectDrawSurface7})) {
            delete surface;
            for (Surface* s : chain) {
                destroy(s);
            }
            return needMemory(cpu, 64 * count);
        }
        chain.push_back(surface);
    }
    for (U32 i = 0; i + 1 < chain.size(); i++) {
        chain[i]->attached = chain[i + 1];
    }
    if (chain.size() > 1) {
        chain.back()->attached = chain[0];
        chain[0]->chainOwner = true;
    }
    cpu->memory->writed(out, chain[0]->slotOf(surfaceIface));
    klog_fmt("d3d7: CreateSurface %dx%d %d bits caps %x, %d in the chain", width, height, format.bits, caps, count);
    return DD_OK;
}

U32 getAttachedSurface(CPU* cpu, Surface* surface, U32 iface, U32 capsAddress, U32 out) {
    U32 wanted = cpu->memory->readd(capsAddress);
    for (Surface* next = surface->attached; next && next != surface; next = next->attached) {
        if ((next->caps & wanted) == wanted) {
            next->refs++;
            cpu->memory->writed(out, next->slotOf(iface));
            return DD_OK;
        }
    }
    klog_fmt("d3d7: GetAttachedSurface caps %x not found", wanted);
    return DDERR_NOTFOUND;
}

U32 blt(CPU* cpu, Surface* target, U32 rect, U32 source, U32 flags, U32 fx) {
    if (!(flags & DDBLT_COLORFILL) || source) {
        // TODO: copies between surfaces.
        return notImplemented(M_IDirectDrawSurface7_Blt);
    }
    if (!fx) {
        return DDERR_INVALIDPARAMS;
    }
    if (!ensureGL(cpu, target->ddraw) || !ensureFramebuffer(target)) {
        return DDERR_GENERIC;
    }
    U32 colour = cpu->memory->readd(fx + FX_FILLCOLOR);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    if (rect) {
        S32 left = (S32)cpu->memory->readd(rect), top = (S32)cpu->memory->readd(rect + 4);
        S32 right = (S32)cpu->memory->readd(rect + 8), bottom = (S32)cpu->memory->readd(rect + 12);
        glEnable(GL_SCISSOR_TEST);
        glScissor(left, top, right - left, bottom - top);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    const PixelFormat& f = target->format;
    glClearColor(channel(colour, f.r), channel(colour, f.g), channel(colour, f.b), f.a ? channel(colour, f.a) : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    return DD_OK;
}

U32 flip(CPU* cpu, Surface* primary) {
    Surface* back = primary->attached;
    if (!back || !primary->chainOwner) {
        return DDERR_NOTFLIPPABLE;
    }
    State& s = state();
    if (!ensureGL(cpu, primary->ddraw) || !ensureFramebuffer(back)) {
        return DDERR_GENERIC;
    }
    S32 width = s.window->width(), height = s.window->height();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, back->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, back->width, back->height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    KNativeSystem::getOpenGL()->glSwapBuffers(cpu->thread, s.window);
    return DD_OK;
}

U32 call(CPU* cpu, U32 id) {
    State& s = state();
    U32 iface = id >> 7;
    U32 method = id & 0x7f;

    if (iface == IF_BW) {
        switch (id) {
        case M_BW_Register: {
            U32 count = std::min<U32>(ARG(2), 7);
            for (U32 i = 0; i < count; i++) {
                s.vtables[i + 1] = cpu->memory->readd(ARG(1) + 4 * i);
            }
            klog_fmt("d3d7: native DirectDraw 7 layer, %d interfaces", count);
            return DD_OK;
        }
        case M_BW_DirectDrawCreateEx:
            return directDrawCreate(cpu, ARG(2), ARG(3));
        case M_BW_GetRequest: {
            auto it = s.requests.find(cpu->thread->id);
            return it == s.requests.end() ? 1024 * 1024 : it->second;
        }
        case M_BW_Provide:
            s.requests.erase(cpu->thread->id);
            if (ARG(1) && ARG(2)) {
                s.chunks.push_back({ARG(1), ARG(2), 0});
            } else {
                s.failedThreads.insert(cpu->thread->id);
            }
            return DD_OK;
        case M_BW_SetWindow: {
            DDraw* ddraw = lookup<DDraw>(ARG(1));
            if (!ddraw) {
                return DDERR_INVALIDOBJECT;
            }
            ddraw->hwnd = ARG(2);
            ddraw->xwindow = ARG(3);
            klog_fmt("d3d7: window %x, X window %x", ddraw->hwnd, ddraw->xwindow);
            return DD_OK;
        }
        case M_BW_Log:
            klog_fmt("%s", cpu->memory->readString(ARG(1)).c_str());
            return DD_OK;
        case M_BW_QueryInterface:
            return queryInterface(cpu, ARG(1), ARG(2), ARG(3));
        }
        return notImplemented(id);
    }

    // IUnknown: the same three methods first in every interface.
    if (method == 1 || method == 2) {
        auto it = s.slots.find(ARG(1));
        if (it == s.slots.end()) {
            return 0;
        }
        Object* object = it->second.object;
        if (method == 1) {
            return ++object->refs;
        }
        U32 refs = --object->refs;
        if (!refs) {
            destroy(object);
        }
        return refs;
    }

    switch (id) {
    case M_IDirectDraw_SetCooperativeLevel:
    case M_IDirectDraw7_SetCooperativeLevel: {
        DDraw* ddraw = lookup<DDraw>(ARG(1));
        if (!ddraw) {
            return DDERR_INVALIDOBJECT;
        }
        ddraw->coopFlags = ARG(3);
        return DD_OK;
    }
    case M_IDirectDraw_SetDisplayMode:
    case M_IDirectDraw7_SetDisplayMode: {
        DDraw* ddraw = lookup<DDraw>(ARG(1));
        if (!ddraw) {
            return DDERR_INVALIDOBJECT;
        }
        ddraw->width = ARG(2);
        ddraw->height = ARG(3);
        ddraw->bpp = ARG(4);
        klog_fmt("d3d7: display mode %dx%dx%d", ddraw->width, ddraw->height, ddraw->bpp);
        return DD_OK;
    }
    case M_IDirectDraw_CreateSurface:
    case M_IDirectDraw7_CreateSurface: {
        DDraw* ddraw = lookup<DDraw>(ARG(1));
        if (!ddraw) {
            return DDERR_INVALIDOBJECT;
        }
        return createSurface(cpu, ddraw, id == M_IDirectDraw7_CreateSurface, ARG(2), ARG(3));
    }
    case M_IDirectDrawSurface_GetAttachedSurface:
    case M_IDirectDrawSurface7_GetAttachedSurface: {
        Surface* surface = lookup<Surface>(ARG(1));
        if (!surface || !ARG(2) || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        return getAttachedSurface(cpu, surface, interfaceOf(ARG(1)), ARG(2), ARG(3));
    }
    case M_IDirectDrawSurface_GetSurfaceDesc:
    case M_IDirectDrawSurface7_GetSurfaceDesc: {
        Surface* surface = lookup<Surface>(ARG(1));
        if (!surface || !ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        writeSurfaceDesc(cpu, ARG(2), surface, id == M_IDirectDrawSurface7_GetSurfaceDesc);
        return DD_OK;
    }
    case M_IDirectDrawSurface_Blt:
    case M_IDirectDrawSurface7_Blt: {
        Surface* surface = lookup<Surface>(ARG(1));
        if (!surface) {
            return DDERR_INVALIDOBJECT;
        }
        return blt(cpu, surface, ARG(2), ARG(3), ARG(5), ARG(6));
    }
    case M_IDirectDrawSurface_Flip:
    case M_IDirectDrawSurface7_Flip: {
        Surface* surface = lookup<Surface>(ARG(1));
        if (!surface) {
            return DDERR_INVALIDOBJECT;
        }
        return flip(cpu, surface);
    }
    }
    return notImplemented(id);
}

} // namespace

void d3d7Call(CPU* cpu, U32 index) {
    std::lock_guard<std::recursive_mutex> lock(state().mutex);
    EAX = call(cpu, index & 0xffff);
}

#endif
