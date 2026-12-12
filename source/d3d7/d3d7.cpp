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
// The DirectDraw and surface interfaces of every version share one handler each: a method's
// number is mapped to the same method of the version 7 interface (canonical()). Version 4 and
// 7 interfaces use DDSURFACEDESC2, the older ones DDSURFACEDESC.
//
// Render targets are WebGL framebuffers that keep row 0 at the top, as Direct3D does; Flip
// turns the picture over once when it copies the back buffer to the window.

#include "boxedwine.h"
#include "d3d7.h"

#ifdef BOXEDWINE_D3D7
#include <GLES3/gl3.h>
#include <bitset>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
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
    IF_IUnknown = D3D7_INTERFACE_COUNT,
};

static_assert(IF_IDirectDraw7 == IF_IDirectDraw + 3 && IF_IDirectDrawSurface7 == IF_IDirectDrawSurface + 3,
              "gen_stubs.py must list the versions of an interface family in order");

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

const char* interfaceNames[] = {
#define D3D7_INTERFACE(index, name, count) #name,
#define D3D7_METHOD(id, iface, method, argc)
#include "d3d7_methods.h"
#undef D3D7_INTERFACE
#undef D3D7_METHOD
    "IUnknown",
};

// HRESULTs
const U32 DD_OK = 0;
const U32 E_NOTIMPL_ = 0x80004001;
const U32 E_NOINTERFACE_ = 0x80004002;
const U32 DDERR_INVALIDPARAMS = 0x80070057;
const U32 DDERR_OUTOFMEMORY = 0x8007000E;
const U32 DDERR_GENERIC = 0x80004005;
const U32 DDERR_ALREADYINITIALIZED = 0x88760005;
const U32 DDERR_INVALIDOBJECT = 0x88760082;
const U32 DDERR_NOTFOUND = 0x887600FF;
const U32 DDERR_NOTFLIPPABLE = 0x88760246;
const U32 DDERR_NOCOLORKEY = 0x887600D7;
const U32 DDERR_NOTLOCKED = 0x88760248;
const U32 DDERR_SURFACEALREADYATTACHED = 0x887601A4;
const U32 DDERR_SURFACENOTATTACHED = 0x887601CC;
const U32 D3DERR_SCENE_IN_SCENE = 0x8876031D;
const U32 D3DERR_SCENE_NOT_IN_SCENE = 0x8876031E;
const U32 D3DERR_INVALIDSTATEBLOCK = 0x887602B8;
const U32 D3DERR_INBEGINSTATEBLOCK = 0x887602B9;
const U32 D3DERR_NOTINBEGINSTATEBLOCK = 0x887602BA;
const U32 D3DERR_LIGHT_SET_FAILED = 0x887600BE;

// DDSURFACEDESC(2)
const U32 DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PITCH = 0x8, DDSD_BACKBUFFERCOUNT = 0x20,
          DDSD_ZBUFFERBITDEPTH = 0x40, DDSD_LPSURFACE = 0x800, DDSD_CKSRCBLT = 0x10000, DDSD_PIXELFORMAT = 0x1000,
          DDSD_MIPMAPCOUNT = 0x20000, DDSD_REFRESHRATE = 0x40000;
const U32 DDSCAPS_BACKBUFFER = 0x4, DDSCAPS_COMPLEX = 0x8, DDSCAPS_FLIP = 0x10, DDSCAPS_FRONTBUFFER = 0x20,
          DDSCAPS_OFFSCREENPLAIN = 0x40, DDSCAPS_PRIMARYSURFACE = 0x200, DDSCAPS_SYSTEMMEMORY = 0x800,
          DDSCAPS_TEXTURE = 0x1000, DDSCAPS_3DDEVICE = 0x2000, DDSCAPS_VIDEOMEMORY = 0x4000,
          DDSCAPS_ZBUFFER = 0x20000, DDSCAPS_MIPMAP = 0x400000, DDSCAPS_LOCALVIDMEM = 0x10000000;
const U32 DDSCAPS2_TEXTUREMANAGE = 0x10, DDSCAPS2_MIPMAPSUBLEVEL = 0x10000, DDSCAPS2_D3DTEXTUREMANAGE = 0x20000;
const U32 DDPF_ALPHAPIXELS = 0x1, DDPF_RGB = 0x40, DDPF_ZBUFFER = 0x400, DDPF_STENCILBUFFER = 0x4000;
const U32 DDBLT_COLORFILL = 0x400, DDBLT_KEYSRC = 0x8000, DDBLT_KEYSRCOVERRIDE = 0x10000,
          DDBLT_DEPTHFILL = 0x2000000;
const U32 DDCKEY_DESTBLT = 0x2, DDCKEY_SRCBLT = 0x8;
const U32 DDLOCK_READONLY = 0x10;

const U32 SD_FLAGS = 4, SD_HEIGHT = 8, SD_WIDTH = 12, SD_PITCH = 16, SD_BACKBUFFERCOUNT = 20, SD_MIPMAPCOUNT = 24,
          SD_REFRESHRATE = 24, SD_SURFACE = 36, SD_CKSRCBLT = 64, SD_PIXELFORMAT = 72, SD_CAPS = 104,
          SD_CAPS2 = 108;
const U32 SD1_SIZE = 108, SD2_SIZE = 124;
const U32 FX_FILLCOLOR = 80, FX_CKSRC = 92;

// Direct3D 7
const U32 D3DCLEAR_TARGET = 1, D3DCLEAR_ZBUFFER = 2, D3DCLEAR_STENCIL = 4;
const U32 D3DSBT_ALL = 1;

struct PixelFormat {
    U32 flags = DDPF_RGB;
    U32 bits = 32;
    U32 r = 0xff0000, g = 0xff00, b = 0xff, a = 0;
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
    std::vector<Surface*> attachments;  // flip chain successor, next mip level, attached z-buffer
    Surface* owner = nullptr;           // the complex surface this one was created with
    std::vector<Surface*> owned;        // the surfaces created with this complex surface
    bool hasSrcKey = false, hasDestKey = false;
    U32 srcKey[2] = {}, destKey[2] = {};
    std::map<std::string, std::vector<U8>> privateData;
    U32 memory = 0, memorySize = 0;     // guest memory, given out by Lock
    U32 locks = 0;
    bool dirty = false;                 // the guest memory changed since the last upload
    GLuint texture = 0, framebuffer = 0, depth = 0, boundDepth = 0;

    bool isZ() const { return (caps & DDSCAPS_ZBUFFER) != 0; }
    U32 bytesPerPixel() const { return (format.bits + 7) / 8; }
};

struct Light {
    U32 data[26] = {};
    bool set = false;
    bool enabled = false;
};

const U32 TRANSFORMS = 16;  // WORLD..WORLD3 (1..6) at 1..6, TEXTURE0..7 (16..23) at 8..15

struct DeviceState {
    U32 rs[256] = {};
    U32 tss[8][32] = {};
    U32 textures[8] = {};          // guest interface pointers; looked up when used
    float transforms[TRANSFORMS][16] = {};
    U32 viewport[6] = {};
    U32 material[17] = {};
    std::map<U32, Light> lights;
};

struct StateMask {
    bool all = false;
    std::bitset<256> rs;
    std::bitset<256> tss;          // stage * 32 + state
    std::bitset<8> textures;
    std::bitset<TRANSFORMS> transforms;
    bool viewport = false, material = false;
    std::unordered_set<U32> lights;
};

struct StateBlock {
    DeviceState state;
    StateMask mask;
};

struct Device : Object {
    DDraw* ddraw = nullptr;
    U32 type = 0;
    Surface* target = nullptr;
    DeviceState state;
    std::unordered_map<U32, StateBlock*> blocks;
    U32 nextBlock = 1;
    StateBlock* recording = nullptr;
    bool inScene = false;
    U32 draws = 0;
};

struct VertexBuffer : Object {
    U32 caps = 0, fvf = 0, count = 0, stride = 0;
    U32 memory = 0, size = 0;
    bool dirty = false;
};

struct Chunk {
    U32 base, size, used;
};

struct State {
    std::recursive_mutex mutex;
    U32 vtables[D3D7_INTERFACE_COUNT] = {};
    std::vector<U16> canonical;
    std::unordered_map<U32, Object*> slots;  // interface pointer -> object
    std::vector<Chunk> chunks;
    std::multimap<U32, U32> freeBlocks;      // size -> address
    std::unordered_map<U32, U32> requests;   // thread id -> bytes asked for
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

inline U32 rd(CPU* cpu, U32 address) {
    return cpu->memory->readd(address);
}

inline void wd(CPU* cpu, U32 address, U32 value) {
    cpu->memory->writed(address, value);
}

inline bool isDdraw(U32 iface) {
    return iface >= IF_IDirectDraw && iface <= IF_IDirectDraw7;
}

inline bool isSurface(U32 iface) {
    return iface >= IF_IDirectDrawSurface && iface <= IF_IDirectDrawSurface7;
}

// Interfaces whose methods take DDSURFACEDESC2 and DDSCAPS2.
inline bool usesDesc2(U32 iface) {
    return iface == IF_IDirectDraw4 || iface == IF_IDirectDraw7 || iface == IF_IDirectDrawSurface4 ||
           iface == IF_IDirectDrawSurface7;
}

// The same method of the version 7 interface, for the DirectDraw and surface families.
U32 canonical(U32 id) {
    State& s = state();
    if (s.canonical.empty()) {
        s.canonical.resize(D3D7_INTERFACE_COUNT << 7);
        for (U32 i = 0; i < s.canonical.size(); i++) {
            s.canonical[i] = (U16)i;
        }
        for (const MethodName& m : methodNames) {
            U32 iface = m.id >> 7;
            U32 family = isDdraw(iface) ? IF_IDirectDraw7 : isSurface(iface) ? IF_IDirectDrawSurface7 : 0;
            if (!family || family == iface) {
                continue;
            }
            for (const MethodName& c : methodNames) {
                if ((c.id >> 7) == family && !strcmp(c.method, m.method)) {
                    s.canonical[m.id] = (U16)c.id;
                    break;
                }
            }
        }
    }
    return id < s.canonical.size() ? s.canonical[id] : id;
}

U32 notImplemented(U32 id, U32 result = E_NOTIMPL_) {
    State& s = state();
    if (s.reported.insert(id).second) {
        const MethodName* m = methodName(id);
        klog_fmt("d3d7: %s::%s %s", m ? m->iface : "?", m ? m->method : "?",
                 result == DD_OK ? "ignored for now" : "not implemented");
    }
    return result;
}

// Guest memory ------------------------------------------------------------------------------

U32 roundUp(U32 value, U32 align) {
    return (value + align - 1) & ~(align - 1);
}

U32 guestAlloc(U32 size) {
    State& s = state();
    size = roundUp(std::max<U32>(size, 4), 16);
    auto it = s.freeBlocks.lower_bound(size);
    if (it != s.freeBlocks.end() && it->first <= size * 2) {
        U32 address = it->second;
        s.freeBlocks.erase(it);
        return address;
    }
    for (Chunk& c : s.chunks) {
        U32 start = roundUp(c.base + c.used, 16);
        if (start + size <= c.base + c.size) {
            c.used = start + size - c.base;
            return start;
        }
    }
    return 0;
}

void guestFree(U32 address, U32 size) {
    if (address) {
        state().freeBlocks.emplace(roundUp(std::max<U32>(size, 4), 16), address);
    }
}

bool haveRoom(U32 size) {
    State& s = state();
    size = roundUp(size, 16);
    auto it = s.freeBlocks.lower_bound(size);
    if (it != s.freeBlocks.end() && it->first <= size * 2) {
        return true;
    }
    for (const Chunk& c : s.chunks) {
        if (c.size - c.used >= size + 16) {
            return true;
        }
    }
    return false;
}

// The value for EAX when the memory is not there: ask the guest for it, or give up.
U32 needMemory(CPU* cpu, U32 size) {
    State& s = state();
    U32 thread = cpu->thread->id;
    if (s.failedThreads.erase(thread)) {
        klog_fmt("d3d7: the guest has no %d bytes for us", size);
        return DDERR_OUTOFMEMORY;
    }
    U32 chunk = std::max<U32>(size + 64, 4 * 1024 * 1024);
    s.requests[thread] = roundUp(chunk, 0x10000);
    return D3D7_NEED_MEMORY;
}

// Objects -----------------------------------------------------------------------------------

// Places an object in guest memory with one vtable per interface. False: no memory yet.
bool place(Object* object, std::initializer_list<U32> ifaces, CPU* cpu) {
    U32 guest = guestAlloc(4 * (U32)ifaces.size());
    if (!guest) {
        return false;
    }
    State& s = state();
    object->guest = guest;
    object->ifaces.assign(ifaces.begin(), ifaces.end());
    for (U32 i = 0; i < object->ifaces.size(); i++) {
        wd(cpu, guest + 4 * i, s.vtables[object->ifaces[i]]);
        s.slots[guest + 4 * i] = object;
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
    return dynamic_cast<T*>(it->second);
}

U32 interfaceOf(U32 iface) {
    auto it = state().slots.find(iface);
    if (it == state().slots.end()) {
        return 0;
    }
    return it->second->ifaces[(iface - it->second->guest) / 4];
}

void releaseGL(Surface* surface) {
    State& s = state();
    // TODO: GL objects of surfaces released on another thread than the GL thread leak.
    if (!s.glContext) {
        return;
    }
    if (surface->framebuffer) {
        glDeleteFramebuffers(1, &surface->framebuffer);
    }
    if (surface->texture) {
        glDeleteTextures(1, &surface->texture);
    }
    if (surface->depth) {
        glDeleteRenderbuffers(1, &surface->depth);
    }
    surface->framebuffer = surface->texture = surface->depth = 0;
}

void destroy(Object* object);

void release(Object* object) {
    if (object->refs && --object->refs == 0) {
        Surface* surface = dynamic_cast<Surface*>(object);
        if (!surface || !surface->owner) {
            destroy(object);
        }
    }
}

void destroy(Object* object) {
    State& s = state();
    for (U32 i = 0; i < object->ifaces.size(); i++) {
        s.slots.erase(object->guest + 4 * i);
    }
    guestFree(object->guest, 4 * (U32)object->ifaces.size());
    if (Surface* surface = dynamic_cast<Surface*>(object)) {
        releaseGL(surface);
        guestFree(surface->memory, surface->memorySize);
        Surface* root = surface->owner ? surface->owner : surface;
        auto inChain = [root](Surface* s) { return s == root || s->owner == root; };
        for (Surface* attached : surface->attachments) {
            if (!inChain(attached)) {
                release(attached);  // AddAttachedSurface took a reference
            }
        }
        for (Surface* child : surface->owned) {
            if (!child->refs) {
                destroy(child);
                continue;
            }
            // Still referenced: it lives on alone, without the rest of the chain.
            std::vector<Surface*> keep;
            for (Surface* a : child->attachments) {
                if (!inChain(a)) {
                    keep.push_back(a);
                }
            }
            child->attachments = keep;
            child->owner = nullptr;
        }
    } else if (VertexBuffer* vb = dynamic_cast<VertexBuffer*>(object)) {
        guestFree(vb->memory, vb->size);
    } else if (Device* device = dynamic_cast<Device*>(object)) {
        for (auto& b : device->blocks) {
            delete b.second;
        }
        delete device->recording;
        if (device->target) {
            release(device->target);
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

Surface* attachedZ(Surface* surface) {
    for (Surface* a : surface->attachments) {
        if (a->isZ()) {
            return a;
        }
    }
    return nullptr;
}

bool ensureDepth(Surface* z) {
    if (z->depth) {
        return true;
    }
    GLenum format = z->format.bits <= 16 ? GL_DEPTH_COMPONENT16
                    : (z->format.flags & DDPF_STENCILBUFFER) ? GL_DEPTH24_STENCIL8 : GL_DEPTH_COMPONENT24;
    glGenRenderbuffers(1, &z->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, z->depth);
    glRenderbufferStorage(GL_RENDERBUFFER, format, z->width, z->height);
    return true;
}

// Binds the surface as GL_FRAMEBUFFER with its attached z-buffer.
bool bindTarget(Surface* surface) {
    if (!surface->framebuffer) {
        glGenTextures(1, &surface->texture);
        glBindTexture(GL_TEXTURE_2D, surface->texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, surface->width, surface->height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &surface->framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, surface->framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface->texture, 0);
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, surface->framebuffer);
    }
    Surface* z = attachedZ(surface);
    GLuint depth = 0;
    if (z && z->width == surface->width && z->height == surface->height && ensureDepth(z)) {
        depth = z->depth;
    }
    if (depth != surface->boundDepth) {
        bool stencil = z && (z->format.flags & DDPF_STENCILBUFFER);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
        if (depth) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
                                      GL_RENDERBUFFER, depth);
        }
        surface->boundDepth = depth;
    }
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
    f.flags = rd(cpu, address + 4);
    f.bits = rd(cpu, address + 12);
    f.r = rd(cpu, address + 16);
    f.g = rd(cpu, address + 20);
    f.b = rd(cpu, address + 24);
    f.a = rd(cpu, address + 28);
}

void writePixelFormat(CPU* cpu, U32 address, const PixelFormat& f) {
    wd(cpu, address, 32);
    wd(cpu, address + 4, f.flags);
    wd(cpu, address + 8, 0);
    wd(cpu, address + 12, f.bits);
    wd(cpu, address + 16, f.r);
    wd(cpu, address + 20, f.g);
    wd(cpu, address + 24, f.b);
    wd(cpu, address + 28, f.a);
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

void writeSurfaceDesc(CPU* cpu, U32 address, Surface* surface, bool desc2) {
    U32 size = desc2 ? SD2_SIZE : SD1_SIZE;
    cpu->memory->memset(address, 0, size);
    wd(cpu, address, size);
    U32 flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT;
    wd(cpu, address + SD_HEIGHT, surface->height);
    wd(cpu, address + SD_WIDTH, surface->width);
    wd(cpu, address + SD_PITCH, surface->pitch);
    if (surface->caps & DDSCAPS_MIPMAP) {
        U32 levels = 1;
        for (Surface* s = surface; s; levels++) {
            Surface* next = nullptr;
            for (Surface* a : s->attachments) {
                if (a->caps & DDSCAPS_MIPMAP) {
                    next = a;
                }
            }
            s = next;
            if (!s) {
                break;
            }
        }
        flags |= DDSD_MIPMAPCOUNT;
        wd(cpu, address + SD_MIPMAPCOUNT, levels);
    }
    if (surface->hasSrcKey) {
        flags |= DDSD_CKSRCBLT;
        wd(cpu, address + SD_CKSRCBLT, surface->srcKey[0]);
        wd(cpu, address + SD_CKSRCBLT + 4, surface->srcKey[1]);
    }
    if (surface->owner == nullptr && !surface->owned.empty() && (surface->caps & DDSCAPS_FLIP)) {
        flags |= DDSD_BACKBUFFERCOUNT;
        wd(cpu, address + SD_BACKBUFFERCOUNT, (U32)surface->owned.size());
    }
    wd(cpu, address + SD_FLAGS, flags);
    writePixelFormat(cpu, address + SD_PIXELFORMAT, surface->format);
    wd(cpu, address + SD_CAPS, surface->caps);
    if (desc2) {
        wd(cpu, address + SD_CAPS2, surface->caps2);
    }
}

// DirectDraw ----------------------------------------------------------------------------------

U32 queryInterface(CPU* cpu, U32 iface, U32 wanted, U32 out) {
    auto it = state().slots.find(iface);
    if (it == state().slots.end() || !out) {
        return DDERR_INVALIDPARAMS;
    }
    Object* object = it->second;
    U32 result = wanted == IF_IUnknown ? object->guest : wanted ? object->slotOf(wanted) : 0;
    if (!result) {
        klog_fmt("d3d7: QueryInterface %s -> %s not supported", interfaceNames[interfaceOf(iface)],
                 wanted <= IF_IUnknown ? interfaceNames[wanted] : "?");
        wd(cpu, out, 0);
        return E_NOINTERFACE_;
    }
    object->refs++;
    wd(cpu, out, result);
    return DD_OK;
}

U32 directDrawCreate(CPU* cpu, U32 out, U32 iid) {
    if (!isDdraw(iid)) {
        klog_fmt("d3d7: DirectDrawCreateEx for interface %d", iid);
        return E_NOINTERFACE_;
    }
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    DDraw* ddraw = new DDraw();
    if (!place(ddraw, {IF_IDirectDraw, IF_IDirectDraw2, IF_IDirectDraw4, IF_IDirectDraw7, IF_IDirect3D7}, cpu)) {
        delete ddraw;
        return needMemory(cpu, 64);
    }
    wd(cpu, out, ddraw->slotOf(iid));
    return DD_OK;
}

U32 surfaceIfaceFor(U32 ddrawIface) {
    switch (ddrawIface) {
    case IF_IDirectDraw4:
        return IF_IDirectDrawSurface4;
    case IF_IDirectDraw7:
        return IF_IDirectDrawSurface7;
    default:
        return IF_IDirectDrawSurface;
    }
}

Surface* newSurface(DDraw* ddraw, U32 width, U32 height, const PixelFormat& format, U32 caps, U32 caps2) {
    Surface* surface = new Surface();
    surface->ddraw = ddraw;
    surface->width = width;
    surface->height = height;
    surface->format = format;
    surface->pitch = roundUp(width * ((format.bits + 7) / 8), 4);
    surface->caps = caps;
    surface->caps2 = caps2;
    return surface;
}

U32 createSurface(CPU* cpu, DDraw* ddraw, U32 iface, U32 desc, U32 out) {
    if (!desc || !out) {
        return DDERR_INVALIDPARAMS;
    }
    bool desc2 = usesDesc2(iface);
    U32 flags = rd(cpu, desc + SD_FLAGS);
    U32 caps = (flags & DDSD_CAPS) ? rd(cpu, desc + SD_CAPS) : 0;
    U32 caps2 = (desc2 && (flags & DDSD_CAPS)) ? rd(cpu, desc + SD_CAPS2) : 0;
    U32 backBuffers = (flags & DDSD_BACKBUFFERCOUNT) ? rd(cpu, desc + SD_BACKBUFFERCOUNT) : 0;
    U32 width = (flags & DDSD_WIDTH) ? rd(cpu, desc + SD_WIDTH) : 0;
    U32 height = (flags & DDSD_HEIGHT) ? rd(cpu, desc + SD_HEIGHT) : 0;
    PixelFormat format = displayFormat(ddraw);
    if (flags & DDSD_PIXELFORMAT) {
        readPixelFormat(cpu, desc + SD_PIXELFORMAT, format);
    }
    if (caps & DDSCAPS_ZBUFFER) {
        if (!(flags & DDSD_PIXELFORMAT)) {
            format = PixelFormat();
            format.flags = DDPF_ZBUFFER;
            format.bits = (flags & DDSD_ZBUFFERBITDEPTH) ? rd(cpu, desc + 20) : 16;
            format.r = format.bits == 16 ? 0xffff : 0xffffff;
            format.g = format.b = format.a = 0;
        }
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
    if (!(caps & DDSCAPS_SYSTEMMEMORY) && !(caps2 & (DDSCAPS2_TEXTUREMANAGE | DDSCAPS2_D3DTEXTUREMANAGE))) {
        caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    }
    if (!(caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_TEXTURE | DDSCAPS_ZBUFFER | DDSCAPS_3DDEVICE | DDSCAPS_OFFSCREENPLAIN))) {
        caps |= DDSCAPS_OFFSCREENPLAIN;
    }

    // The surfaces this call makes: a flip chain, a mip chain or one surface.
    std::vector<Surface*> chain;
    bool flip = (caps & DDSCAPS_FLIP) && (caps & DDSCAPS_COMPLEX);
    bool mips = (caps & DDSCAPS_MIPMAP) && (caps & DDSCAPS_COMPLEX);
    U32 count = 1;
    if (flip) {
        count += std::max<U32>(backBuffers, 1);
    } else if (mips) {
        if (flags & DDSD_MIPMAPCOUNT) {
            count = std::max<U32>(rd(cpu, desc + SD_MIPMAPCOUNT), 1);
        } else {
            count = 1;
            for (U32 size = std::max(width, height); size > 1; size >>= 1) {
                count++;
            }
        }
    }
    if (!haveRoom(16 * 4 * count)) {
        return needMemory(cpu, 16 * 4 * count);
    }
    U32 w = width, h = height;
    for (U32 i = 0; i < count; i++) {
        U32 c = caps, c2 = caps2;
        if (flip && i > 0) {
            c &= ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER);
            c |= i == 1 ? DDSCAPS_BACKBUFFER : 0;
        } else if (flip) {
            c |= DDSCAPS_FRONTBUFFER;
        }
        if (mips && i > 0) {
            c2 |= DDSCAPS2_MIPMAPSUBLEVEL;
        }
        Surface* surface = newSurface(ddraw, w, h, format, c, c2);
        if (!place(surface, {IF_IDirectDrawSurface, IF_IDirectDrawSurface3, IF_IDirectDrawSurface4, IF_IDirectDrawSurface7}, cpu)) {
            delete surface;
            for (Surface* s : chain) {
                destroy(s);
            }
            return needMemory(cpu, 16 * 4 * count);
        }
        chain.push_back(surface);
        if (mips) {
            w = std::max<U32>(w / 2, 1);
            h = std::max<U32>(h / 2, 1);
        }
    }
    for (U32 i = 0; i + 1 < chain.size(); i++) {
        chain[i]->attachments.push_back(chain[i + 1]);
    }
    if (flip && chain.size() > 1) {
        chain.back()->attachments.push_back(chain[0]);
    }
    for (U32 i = 1; i < chain.size(); i++) {
        chain[i]->owner = chain[0];
        chain[i]->refs = 0;
        chain[0]->owned.push_back(chain[i]);
    }
    if ((flags & DDSD_CKSRCBLT) && !flip) {
        for (Surface* s : chain) {
            s->hasSrcKey = true;
            s->srcKey[0] = rd(cpu, desc + SD_CKSRCBLT);
            s->srcKey[1] = rd(cpu, desc + SD_CKSRCBLT + 4);
        }
    }
    wd(cpu, out, chain[0]->slotOf(surfaceIfaceFor(iface)));
    return DD_OK;
}

U32 getDisplayMode(CPU* cpu, DDraw* ddraw, U32 iface, U32 desc) {
    if (!desc) {
        return DDERR_INVALIDPARAMS;
    }
    bool desc2 = usesDesc2(iface);
    U32 size = desc2 ? SD2_SIZE : SD1_SIZE;
    PixelFormat f = displayFormat(ddraw);
    cpu->memory->memset(desc, 0, size);
    wd(cpu, desc, size);
    wd(cpu, desc + SD_FLAGS, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE);
    wd(cpu, desc + SD_HEIGHT, ddraw->height);
    wd(cpu, desc + SD_WIDTH, ddraw->width);
    wd(cpu, desc + SD_PITCH, ddraw->width * f.bits / 8);
    wd(cpu, desc + SD_REFRESHRATE, 60);
    writePixelFormat(cpu, desc + SD_PIXELFORMAT, f);
    return DD_OK;
}

U32 ddrawCall(CPU* cpu, U32 id, U32 canon) {
    U32 iface = interfaceOf(ARG(1));
    DDraw* ddraw = lookup<DDraw>(ARG(1));
    if (!ddraw) {
        return DDERR_INVALIDOBJECT;
    }
    switch (canon) {
    case M_IDirectDraw7_SetCooperativeLevel:
        ddraw->coopFlags = ARG(3);
        return DD_OK;
    case M_IDirectDraw7_SetDisplayMode:
        ddraw->width = ARG(2);
        ddraw->height = ARG(3);
        ddraw->bpp = ARG(4);
        klog_fmt("d3d7: display mode %dx%dx%d", ddraw->width, ddraw->height, ddraw->bpp);
        return DD_OK;
    case M_IDirectDraw7_GetDisplayMode:
        return getDisplayMode(cpu, ddraw, iface, ARG(2));
    case M_IDirectDraw7_RestoreDisplayMode:
    case M_IDirectDraw7_Compact:
    case M_IDirectDraw7_FlipToGDISurface:
    case M_IDirectDraw7_RestoreAllSurfaces:
    case M_IDirectDraw7_TestCooperativeLevel:
        return DD_OK;
    case M_IDirectDraw7_WaitForVerticalBlank:
        return DD_OK;
    case M_IDirectDraw7_GetMonitorFrequency:
        if (ARG(2)) {
            wd(cpu, ARG(2), 60);
        }
        return DD_OK;
    case M_IDirectDraw7_GetVerticalBlankStatus:
        if (ARG(2)) {
            wd(cpu, ARG(2), 1);
        }
        return DD_OK;
    case M_IDirectDraw7_GetScanLine:
        if (ARG(2)) {
            wd(cpu, ARG(2), 0);
        }
        return DD_OK;
    case M_IDirectDraw7_Initialize:
        return DDERR_ALREADYINITIALIZED;
    case M_IDirectDraw7_CreateSurface:
        return createSurface(cpu, ddraw, iface, ARG(2), ARG(3));
    }
    return notImplemented(id);
}

// Surfaces ------------------------------------------------------------------------------------

U32 getAttachedSurface(CPU* cpu, Surface* surface, U32 iface, U32 capsAddress, U32 out) {
    U32 wanted = rd(cpu, capsAddress);
    for (Surface* next : surface->attachments) {
        if ((next->caps & wanted) == wanted) {
            next->refs++;
            wd(cpu, out, next->slotOf(iface));
            return DD_OK;
        }
    }
    wd(cpu, out, 0);
    return DDERR_NOTFOUND;
}

// The guest memory of a surface; false: asked the guest for it (EAX in *result).
bool surfaceMemory(CPU* cpu, Surface* surface, U32* result) {
    if (surface->memory) {
        return true;
    }
    U32 size = surface->pitch * surface->height;
    U32 memory = guestAlloc(size);
    if (!memory) {
        *result = needMemory(cpu, size);
        return false;
    }
    cpu->memory->memset(memory, 0, size);
    surface->memory = memory;
    surface->memorySize = size;
    return true;
}

U32 lock(CPU* cpu, Surface* surface, U32 iface, U32 rect, U32 desc, U32 flags) {
    if (!desc) {
        return DDERR_INVALIDPARAMS;
    }
    U32 result;
    if (!surfaceMemory(cpu, surface, &result)) {
        return result;
    }
    if (surface->framebuffer && !surface->isZ()) {
        // TODO: read back what the GPU drew (the game does this twice, for the back buffer).
        notImplemented(M_IDirectDrawSurface7_Lock, DD_OK);
    }
    U32 offset = 0;
    if (rect) {
        offset = rd(cpu, rect + 4) * surface->pitch + rd(cpu, rect) * surface->bytesPerPixel();
    }
    writeSurfaceDesc(cpu, desc, surface, usesDesc2(iface));
    wd(cpu, desc + SD_FLAGS, rd(cpu, desc + SD_FLAGS) | DDSD_LPSURFACE);
    wd(cpu, desc + SD_SURFACE, surface->memory + offset);
    surface->locks++;
    if (!(flags & DDLOCK_READONLY)) {
        surface->dirty = true;
    }
    return DD_OK;
}

U32 colorFill(CPU* cpu, Surface* target, U32 rect, U32 colour) {
    S32 left = 0, top = 0, right = target->width, bottom = target->height;
    if (rect) {
        left = (S32)rd(cpu, rect);
        top = (S32)rd(cpu, rect + 4);
        right = (S32)rd(cpu, rect + 8);
        bottom = (S32)rd(cpu, rect + 12);
    }
    left = std::max(left, 0);
    top = std::max(top, 0);
    right = std::min(right, (S32)target->width);
    bottom = std::min(bottom, (S32)target->height);
    if (right <= left || bottom <= top) {
        return DD_OK;
    }
    if (target->framebuffer || (target->caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_BACKBUFFER | DDSCAPS_3DDEVICE))) {
        if (!ensureGL(cpu, target->ddraw) || !bindTarget(target)) {
            return DDERR_GENERIC;
        }
        glEnable(GL_SCISSOR_TEST);
        glScissor(left, top, right - left, bottom - top);
        const PixelFormat& f = target->format;
        glClearColor(channel(colour, f.r), channel(colour, f.g), channel(colour, f.b), f.a ? channel(colour, f.a) : 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        return DD_OK;
    }
    U32 result;
    if (!surfaceMemory(cpu, target, &result)) {
        return result;
    }
    U32 bpp = target->bytesPerPixel();
    for (S32 y = top; y < bottom; y++) {
        U32 row = target->memory + y * target->pitch + left * bpp;
        for (S32 x = left; x < right; x++, row += bpp) {
            if (bpp == 4) {
                wd(cpu, row, colour);
            } else if (bpp == 2) {
                cpu->memory->writew(row, (U16)colour);
            } else {
                cpu->memory->writeb(row, (U8)colour);
                if (bpp == 3) {
                    cpu->memory->writew(row + 1, (U16)(colour >> 8));
                }
            }
        }
    }
    target->dirty = true;
    return DD_OK;
}

// Copies between surfaces in guest memory, the same pixel size, scaled with nearest pixels.
U32 copyBlt(CPU* cpu, Surface* dst, U32 dstRect, Surface* src, U32 srcRect, U32 flags, U32 fx) {
    if (dst->framebuffer || src->framebuffer || dst->bytesPerPixel() != src->bytesPerPixel()) {
        // TODO: copies to or from what the GPU draws, and between pixel formats.
        notImplemented(M_IDirectDrawSurface7_Blt);
        return DD_OK;
    }
    U32 result;
    if (!surfaceMemory(cpu, dst, &result) || !surfaceMemory(cpu, src, &result)) {
        return result;
    }
    S32 dl = 0, dt = 0, dr = dst->width, db = dst->height, sl = 0, st = 0, sr = src->width, sb = src->height;
    if (dstRect) {
        dl = rd(cpu, dstRect); dt = rd(cpu, dstRect + 4); dr = rd(cpu, dstRect + 8); db = rd(cpu, dstRect + 12);
    }
    if (srcRect) {
        sl = rd(cpu, srcRect); st = rd(cpu, srcRect + 4); sr = rd(cpu, srcRect + 8); sb = rd(cpu, srcRect + 12);
    }
    if (dr <= dl || db <= dt || sr <= sl || sb <= st) {
        return DD_OK;
    }
    bool keyed = (flags & (DDBLT_KEYSRC | DDBLT_KEYSRCOVERRIDE)) != 0;
    U32 keyLow = 0, keyHigh = 0;
    if (flags & DDBLT_KEYSRCOVERRIDE) {
        keyLow = rd(cpu, fx + FX_CKSRC);
        keyHigh = rd(cpu, fx + FX_CKSRC + 4);
    } else if (keyed) {
        keyed = src->hasSrcKey;
        keyLow = src->srcKey[0];
        keyHigh = src->srcKey[1];
    }
    U32 bpp = dst->bytesPerPixel();
    U32 mask = bpp == 4 ? 0xffffffff : (1u << (bpp * 8)) - 1;
    std::vector<U8> srcRow((sr - sl) * bpp), dstRow((dr - dl) * bpp);
    for (S32 y = dt; y < db; y++) {
        if (y < 0 || y >= (S32)dst->height) {
            continue;
        }
        S32 sy = st + (S32)((long long)(y - dt) * (sb - st) / (db - dt));
        cpu->memory->memcpy(srcRow.data(), src->memory + sy * src->pitch + sl * bpp, (U32)srcRow.size());
        U32 dstAddress = dst->memory + y * dst->pitch + dl * bpp;
        if (keyed) {
            cpu->memory->memcpy(dstRow.data(), dstAddress, (U32)dstRow.size());
        }
        for (S32 x = 0; x < dr - dl; x++) {
            S32 sx = (S32)((long long)x * (sr - sl) / (dr - dl));
            U32 pixel = 0;
            memcpy(&pixel, &srcRow[sx * bpp], bpp);
            if (keyed && (pixel & mask) >= (keyLow & mask) && (pixel & mask) <= (keyHigh & mask)) {
                continue;
            }
            memcpy(&dstRow[x * bpp], &pixel, bpp);
        }
        cpu->memory->memcpy(dstAddress, dstRow.data(), (U32)dstRow.size());
    }
    dst->dirty = true;
    return DD_OK;
}

U32 flip(CPU* cpu, Surface* primary) {
    Surface* back = primary->attachments.empty() ? nullptr : primary->attachments[0];
    if (!back || !(primary->caps & DDSCAPS_FLIP)) {
        return DDERR_NOTFLIPPABLE;
    }
    State& s = state();
    if (!ensureGL(cpu, primary->ddraw) || !bindTarget(back)) {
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

std::string guidKey(CPU* cpu, U32 address) {
    std::string key(16, '\0');
    cpu->memory->memcpy(&key[0], address, 16);
    return key;
}

U32 surfaceCall(CPU* cpu, U32 id, U32 canon) {
    U32 iface = interfaceOf(ARG(1));
    Surface* surface = lookup<Surface>(ARG(1));
    if (!surface) {
        return DDERR_INVALIDOBJECT;
    }
    switch (canon) {
    case M_IDirectDrawSurface7_GetAttachedSurface:
        if (!ARG(2) || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        return getAttachedSurface(cpu, surface, iface, ARG(2), ARG(3));
    case M_IDirectDrawSurface7_AddAttachedSurface: {
        Surface* attached = lookup<Surface>(ARG(2));
        if (!attached) {
            return DDERR_INVALIDPARAMS;
        }
        for (Surface* a : surface->attachments) {
            if (a == attached) {
                return DDERR_SURFACEALREADYATTACHED;
            }
        }
        attached->refs++;
        surface->attachments.push_back(attached);
        return DD_OK;
    }
    case M_IDirectDrawSurface7_DeleteAttachedSurface: {
        Surface* attached = lookup<Surface>(ARG(3));
        for (U32 i = 0; i < surface->attachments.size(); i++) {
            if (surface->attachments[i] == attached && attached->owner != surface) {
                surface->attachments.erase(surface->attachments.begin() + i);
                release(attached);
                return DD_OK;
            }
        }
        return DDERR_SURFACENOTATTACHED;
    }
    case M_IDirectDrawSurface7_GetSurfaceDesc:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        writeSurfaceDesc(cpu, ARG(2), surface, usesDesc2(iface));
        return DD_OK;
    case M_IDirectDrawSurface7_GetPixelFormat:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        writePixelFormat(cpu, ARG(2), surface->format);
        return DD_OK;
    case M_IDirectDrawSurface7_GetCaps:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        wd(cpu, ARG(2), surface->caps);
        if (usesDesc2(iface)) {
            wd(cpu, ARG(2) + 4, surface->caps2);
            wd(cpu, ARG(2) + 8, 0);
            wd(cpu, ARG(2) + 12, 0);
        }
        return DD_OK;
    case M_IDirectDrawSurface7_Lock:
        return lock(cpu, surface, iface, ARG(2), ARG(3), ARG(4));
    case M_IDirectDrawSurface7_Unlock:
        if (!surface->locks) {
            return DDERR_NOTLOCKED;
        }
        surface->locks--;
        return DD_OK;
    case M_IDirectDrawSurface7_Blt: {
        U32 flags = ARG(5);
        if (flags & DDBLT_COLORFILL) {
            if (!ARG(6)) {
                return DDERR_INVALIDPARAMS;
            }
            return colorFill(cpu, surface, ARG(2), rd(cpu, ARG(6) + FX_FILLCOLOR));
        }
        if (flags & DDBLT_DEPTHFILL) {
            // TODO: z-buffer fills; Clear does the same for the game.
            return notImplemented(id, DD_OK);
        }
        Surface* src = lookup<Surface>(ARG(3));
        if (!src) {
            return DDERR_INVALIDPARAMS;
        }
        return copyBlt(cpu, surface, ARG(2), src, ARG(4), flags, ARG(6));
    }
    case M_IDirectDrawSurface7_Flip:
        return flip(cpu, surface);
    case M_IDirectDrawSurface7_SetColorKey: {
        U32 flags = ARG(2), key = ARG(3);
        bool* has = (flags & DDCKEY_SRCBLT) ? &surface->hasSrcKey : (flags & DDCKEY_DESTBLT) ? &surface->hasDestKey : nullptr;
        U32* value = (flags & DDCKEY_SRCBLT) ? surface->srcKey : surface->destKey;
        if (!has) {
            return notImplemented(id, DD_OK);
        }
        *has = key != 0;
        if (key) {
            value[0] = rd(cpu, key);
            value[1] = rd(cpu, key + 4);
        }
        surface->dirty = true;
        return DD_OK;
    }
    case M_IDirectDrawSurface7_GetColorKey: {
        U32 flags = ARG(2), key = ARG(3);
        bool has = (flags & DDCKEY_SRCBLT) ? surface->hasSrcKey : surface->hasDestKey;
        U32* value = (flags & DDCKEY_SRCBLT) ? surface->srcKey : surface->destKey;
        if (!has) {
            return DDERR_NOCOLORKEY;
        }
        wd(cpu, key, value[0]);
        wd(cpu, key + 4, value[1]);
        return DD_OK;
    }
    case M_IDirectDrawSurface7_SetPrivateData: {
        std::vector<U8> data(ARG(4));
        if (ARG(4)) {
            cpu->memory->memcpy(data.data(), ARG(3), ARG(4));
        }
        surface->privateData[guidKey(cpu, ARG(2))] = data;
        return DD_OK;
    }
    case M_IDirectDrawSurface7_GetPrivateData: {
        auto it = surface->privateData.find(guidKey(cpu, ARG(2)));
        if (it == surface->privateData.end()) {
            return DDERR_NOTFOUND;
        }
        U32 size = rd(cpu, ARG(4));
        wd(cpu, ARG(4), (U32)it->second.size());
        if (size < it->second.size()) {
            return 0x887600E1;  // DDERR_MOREDATA
        }
        if (!it->second.empty()) {
            cpu->memory->memcpy(ARG(3), it->second.data(), (U32)it->second.size());
        }
        return DD_OK;
    }
    case M_IDirectDrawSurface7_FreePrivateData:
        return surface->privateData.erase(guidKey(cpu, ARG(2))) ? DD_OK : DDERR_NOTFOUND;
    case M_IDirectDrawSurface7_GetDDInterface: {
        U32 want = iface == IF_IDirectDrawSurface7 ? IF_IDirectDraw7
                   : iface == IF_IDirectDrawSurface4 ? IF_IDirectDraw4 : IF_IDirectDraw;
        surface->ddraw->refs++;
        wd(cpu, ARG(2), surface->ddraw->slotOf(want));
        return DD_OK;
    }
    case M_IDirectDrawSurface7_IsLost:
    case M_IDirectDrawSurface7_Restore:
    case M_IDirectDrawSurface7_PageLock:
    case M_IDirectDrawSurface7_PageUnlock:
    case M_IDirectDrawSurface7_GetBltStatus:
    case M_IDirectDrawSurface7_GetFlipStatus:
    case M_IDirectDrawSurface7_SetPriority:
    case M_IDirectDrawSurface7_SetLOD:
    case M_IDirectDrawSurface7_SetClipper:
        return DD_OK;
    case M_IDirectDrawSurface7_Initialize:
        return DDERR_ALREADYINITIALIZED;
    }
    return notImplemented(id);
}

// Direct3D 7 ----------------------------------------------------------------------------------

U32 fvfStride(U32 fvf) {
    U32 size = 0;
    switch (fvf & 0xe) {
    case 0x2: size += 12; break;  // XYZ
    case 0x4: size += 16; break;  // XYZRHW
    case 0x6: size += 16; break;  // XYZB1
    case 0x8: size += 20; break;
    case 0xa: size += 24; break;
    case 0xc: size += 28; break;
    case 0xe: size += 32; break;
    }
    if (fvf & 0x10) size += 12;  // NORMAL
    if (fvf & 0x20) size += 4;   // RESERVED1
    if (fvf & 0x40) size += 4;   // DIFFUSE
    if (fvf & 0x80) size += 4;   // SPECULAR
    U32 textures = (fvf >> 8) & 0xf;
    for (U32 i = 0; i < textures; i++) {
        static const U32 floats[4] = {2, 3, 4, 1};
        size += 4 * floats[(fvf >> (16 + 2 * i)) & 3];
    }
    return size;
}

const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

int transformIndex(U32 type) {
    if (type >= 1 && type <= 6) {
        return (int)type;
    }
    if (type >= 16 && type <= 23) {
        return (int)type - 8;
    }
    return -1;
}

void defaultState(DeviceState& st, Surface* target) {
    U32* rs = st.rs;
    float one = 1.0f;
    U32 fone;
    memcpy(&fone, &one, 4);
    rs[4] = 1;           // TEXTUREPERSPECTIVE
    rs[7] = target && attachedZ(target) ? 1 : 0;  // ZENABLE
    rs[8] = 3;           // FILLMODE solid
    rs[9] = 2;           // SHADEMODE gouraud
    rs[14] = 1;          // ZWRITEENABLE
    rs[16] = 1;          // LASTPIXEL
    rs[19] = 2;          // SRCBLEND one
    rs[20] = 1;          // DESTBLEND zero
    rs[22] = 3;          // CULLMODE ccw
    rs[23] = 4;          // ZFUNC lessequal
    rs[25] = 8;          // ALPHAFUNC always
    rs[37] = fone;       // FOGEND
    rs[38] = fone;       // FOGDENSITY
    rs[53] = rs[54] = rs[55] = 1;  // STENCILFAIL, ZFAIL, PASS keep
    rs[56] = 8;          // STENCILFUNC always
    rs[58] = rs[59] = rs[60] = 0xffffffff;  // STENCILMASK, WRITEMASK, TEXTUREFACTOR
    rs[136] = 1;         // CLIPPING
    rs[137] = 1;         // LIGHTING
    rs[141] = 1;         // COLORVERTEX
    rs[142] = 1;         // LOCALVIEWER
    rs[145] = 1;         // DIFFUSEMATERIALSOURCE color1
    rs[146] = 2;         // SPECULARMATERIALSOURCE color2
    for (U32 stage = 0; stage < 8; stage++) {
        U32* t = st.tss[stage];
        t[1] = stage ? 1 : 4;  // COLOROP disable / modulate
        t[2] = 2;              // COLORARG1 texture
        t[3] = 1;              // COLORARG2 current
        t[4] = stage ? 1 : 2;  // ALPHAOP disable / selectarg1
        t[5] = 2;              // ALPHAARG1 texture
        t[6] = 1;              // ALPHAARG2 current
        t[11] = stage;         // TEXCOORDINDEX
        t[12] = t[13] = t[14] = 1;  // ADDRESS wrap
        t[16] = t[17] = t[18] = 1;  // MAG point, MIN point, MIP none
        t[21] = 1;             // MAXANISOTROPY
    }
    for (U32 i = 0; i < TRANSFORMS; i++) {
        memcpy(st.transforms[i], identity, sizeof(identity));
    }
    float zRange[2] = {0.0f, 1.0f};
    st.viewport[0] = 0;
    st.viewport[1] = 0;
    st.viewport[2] = target ? target->width : 0;
    st.viewport[3] = target ? target->height : 0;
    memcpy(&st.viewport[4], zRange, 8);
}

void copyMasked(DeviceState& to, const DeviceState& from, const StateMask& mask) {
    if (mask.all) {
        to = from;
        return;
    }
    for (U32 i = 0; i < 256; i++) {
        if (mask.rs[i]) {
            to.rs[i] = from.rs[i];
        }
        if (mask.tss[i]) {
            to.tss[i / 32][i % 32] = from.tss[i / 32][i % 32];
        }
    }
    for (U32 i = 0; i < 8; i++) {
        if (mask.textures[i]) {
            to.textures[i] = from.textures[i];
        }
    }
    for (U32 i = 0; i < TRANSFORMS; i++) {
        if (mask.transforms[i]) {
            memcpy(to.transforms[i], from.transforms[i], 64);
        }
    }
    if (mask.viewport) {
        memcpy(to.viewport, from.viewport, sizeof(to.viewport));
    }
    if (mask.material) {
        memcpy(to.material, from.material, sizeof(to.material));
    }
    for (U32 light : mask.lights) {
        auto it = from.lights.find(light);
        if (it != from.lights.end()) {
            to.lights[light] = it->second;
        }
    }
}

// Where Set* calls go: the state block being recorded, or the device.
DeviceState& target(Device* device) {
    return device->recording ? device->recording->state : device->state;
}

StateMask* recordMask(Device* device) {
    return device->recording ? &device->recording->mask : nullptr;
}

U32 createDevice(CPU* cpu, U32 iface, U32 type, U32 surfaceIface, U32 out) {
    DDraw* ddraw = lookup<DDraw>(iface);
    Surface* surface = lookup<Surface>(surfaceIface);
    if (!ddraw || !surface || !out) {
        return DDERR_INVALIDPARAMS;
    }
    Device* device = new Device();
    if (!place(device, {IF_IDirect3DDevice7}, cpu)) {
        delete device;
        return needMemory(cpu, 64);
    }
    device->ddraw = ddraw;
    device->type = type;
    device->target = surface;
    surface->refs++;
    defaultState(device->state, surface);
    wd(cpu, out, device->guest);
    klog_fmt("d3d7: device type %d on %dx%d %d bits, z-buffer %s", type, surface->width, surface->height,
             surface->format.bits, attachedZ(surface) ? "attached" : "none");
    return DD_OK;
}

U32 createVertexBuffer(CPU* cpu, U32 desc, U32 out) {
    if (!desc || !out) {
        return DDERR_INVALIDPARAMS;
    }
    VertexBuffer* vb = new VertexBuffer();
    if (!place(vb, {IF_IDirect3DVertexBuffer7}, cpu)) {
        delete vb;
        return needMemory(cpu, 64);
    }
    vb->caps = rd(cpu, desc + 4);
    vb->fvf = rd(cpu, desc + 8);
    vb->count = rd(cpu, desc + 12);
    vb->stride = fvfStride(vb->fvf);
    vb->size = vb->stride * vb->count;
    wd(cpu, out, vb->guest);
    return DD_OK;
}

U32 d3dCall(CPU* cpu, U32 id) {
    DDraw* ddraw = lookup<DDraw>(ARG(1));
    if (!ddraw) {
        return DDERR_INVALIDOBJECT;
    }
    switch (id) {
    case M_IDirect3D7_CreateVertexBuffer:
        return createVertexBuffer(cpu, ARG(2), ARG(3));
    case M_IDirect3D7_EvictManagedTextures:
        return DD_OK;
    }
    return notImplemented(id);
}

U32 vertexBufferCall(CPU* cpu, U32 id) {
    VertexBuffer* vb = lookup<VertexBuffer>(ARG(1));
    if (!vb) {
        return DDERR_INVALIDOBJECT;
    }
    switch (id) {
    case M_IDirect3DVertexBuffer7_Lock: {
        if (!vb->memory) {
            U32 memory = guestAlloc(vb->size);
            if (!memory) {
                return needMemory(cpu, vb->size);
            }
            vb->memory = memory;
        }
        if (ARG(3)) {
            wd(cpu, ARG(3), vb->memory);
        }
        if (ARG(4)) {
            wd(cpu, ARG(4), vb->size);
        }
        vb->dirty = true;
        return DD_OK;
    }
    case M_IDirect3DVertexBuffer7_Unlock:
    case M_IDirect3DVertexBuffer7_Optimize:
        return DD_OK;
    case M_IDirect3DVertexBuffer7_GetVertexBufferDesc:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        wd(cpu, ARG(2), 16);
        wd(cpu, ARG(2) + 4, vb->caps);
        wd(cpu, ARG(2) + 8, vb->fvf);
        wd(cpu, ARG(2) + 12, vb->count);
        return DD_OK;
    case M_IDirect3DVertexBuffer7_ProcessVertices:
        // TODO: transform, light and clip into the destination buffer (step 3).
        return notImplemented(id, DD_OK);
    }
    return notImplemented(id);
}

void multiply(float* out, const float* a, const float* b) {
    float r[16];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
        }
    }
    memcpy(out, r, sizeof(r));
}

U32 clear(CPU* cpu, Device* device, U32 count, U32 rects, U32 flags, U32 colour, U32 zBits, U32 stencil) {
    Surface* rt = device->target;
    if (!ensureGL(cpu, device->ddraw) || !bindTarget(rt)) {
        return DDERR_GENERIC;
    }
    GLbitfield mask = 0;
    if (flags & D3DCLEAR_TARGET) {
        glClearColor(((colour >> 16) & 0xff) / 255.0f, ((colour >> 8) & 0xff) / 255.0f, (colour & 0xff) / 255.0f,
                     ((colour >> 24) & 0xff) / 255.0f);
        mask |= GL_COLOR_BUFFER_BIT;
    }
    if ((flags & D3DCLEAR_ZBUFFER) && rt->boundDepth) {
        float z;
        memcpy(&z, &zBits, 4);
        glDepthMask(GL_TRUE);
        glClearDepthf(z);
        mask |= GL_DEPTH_BUFFER_BIT;
    }
    if ((flags & D3DCLEAR_STENCIL) && rt->boundDepth) {
        glStencilMask(0xff);
        glClearStencil((GLint)stencil);
        mask |= GL_STENCIL_BUFFER_BIT;
    }
    if (!mask) {
        return DD_OK;
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_SCISSOR_TEST);
    const U32* vp = device->state.viewport;
    if (!count || !rects) {
        glScissor(vp[0], vp[1], vp[2], vp[3]);
        glClear(mask);
    } else {
        for (U32 i = 0; i < count; i++) {
            U32 r = rects + 16 * i;
            S32 x1 = rd(cpu, r), y1 = rd(cpu, r + 4), x2 = rd(cpu, r + 8), y2 = rd(cpu, r + 12);
            glScissor(x1, y1, x2 - x1, y2 - y1);
            glClear(mask);
        }
    }
    glDisable(GL_SCISSOR_TEST);
    return DD_OK;
}

U32 deviceCall(CPU* cpu, U32 id) {
    Device* device = lookup<Device>(ARG(1));
    if (!device) {
        return DDERR_INVALIDOBJECT;
    }
    DeviceState& st = device->state;
    switch (id) {
    case M_IDirect3DDevice7_BeginScene:
        if (device->inScene) {
            return D3DERR_SCENE_IN_SCENE;
        }
        device->inScene = true;
        return DD_OK;
    case M_IDirect3DDevice7_EndScene:
        if (!device->inScene) {
            return D3DERR_SCENE_NOT_IN_SCENE;
        }
        device->inScene = false;
        return DD_OK;
    case M_IDirect3DDevice7_GetDirect3D:
        device->ddraw->refs++;
        wd(cpu, ARG(2), device->ddraw->slotOf(IF_IDirect3D7));
        return DD_OK;
    case M_IDirect3DDevice7_SetRenderTarget: {
        Surface* surface = lookup<Surface>(ARG(2));
        if (!surface) {
            return DDERR_INVALIDPARAMS;
        }
        surface->refs++;
        release(device->target);
        device->target = surface;
        return DD_OK;
    }
    case M_IDirect3DDevice7_GetRenderTarget:
        device->target->refs++;
        wd(cpu, ARG(2), device->target->slotOf(IF_IDirectDrawSurface7));
        return DD_OK;
    case M_IDirect3DDevice7_Clear:
        return clear(cpu, device, ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7));
    case M_IDirect3DDevice7_SetTransform: {
        int i = transformIndex(ARG(2));
        if (i < 0 || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(target(device).transforms[i], ARG(3), 64);
        if (StateMask* m = recordMask(device)) {
            m->transforms[i] = true;
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_GetTransform: {
        int i = transformIndex(ARG(2));
        if (i < 0 || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(ARG(3), st.transforms[i], 64);
        return DD_OK;
    }
    case M_IDirect3DDevice7_MultiplyTransform: {
        int i = transformIndex(ARG(2));
        if (i < 0 || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        float m[16];
        cpu->memory->memcpy(m, ARG(3), 64);
        multiply(st.transforms[i], m, st.transforms[i]);
        return DD_OK;
    }
    case M_IDirect3DDevice7_SetViewport:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(target(device).viewport, ARG(2), 24);
        if (StateMask* m = recordMask(device)) {
            m->viewport = true;
        }
        return DD_OK;
    case M_IDirect3DDevice7_GetViewport:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(ARG(2), st.viewport, 24);
        return DD_OK;
    case M_IDirect3DDevice7_SetMaterial:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(target(device).material, ARG(2), 68);
        if (StateMask* m = recordMask(device)) {
            m->material = true;
        }
        return DD_OK;
    case M_IDirect3DDevice7_GetMaterial:
        if (!ARG(2)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(ARG(2), st.material, 68);
        return DD_OK;
    case M_IDirect3DDevice7_SetLight: {
        if (!ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        Light& light = target(device).lights[ARG(2)];
        cpu->memory->memcpy(light.data, ARG(3), 104);
        light.set = true;
        if (StateMask* m = recordMask(device)) {
            m->lights.insert(ARG(2));
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_GetLight: {
        auto it = st.lights.find(ARG(2));
        if (it == st.lights.end() || !it->second.set || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        cpu->memory->memcpy(ARG(3), it->second.data, 104);
        return DD_OK;
    }
    case M_IDirect3DDevice7_LightEnable: {
        Light& light = target(device).lights[ARG(2)];
        if (!light.set) {
            // Direct3D enables a default directional light.
            float data[26] = {};
            memcpy(data, light.data, sizeof(data));
            U32 directional = 3;
            memcpy(&data[0], &directional, 4);
            data[1] = data[2] = data[3] = 1.0f;  // diffuse white
            data[12] = 1.0f;                     // direction (0, 0, 1)
            memcpy(light.data, data, sizeof(data));
            light.set = true;
        }
        light.enabled = ARG(3) != 0;
        if (StateMask* m = recordMask(device)) {
            m->lights.insert(ARG(2));
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_GetLightEnable: {
        auto it = st.lights.find(ARG(2));
        if (it == st.lights.end() || !it->second.set) {
            return DDERR_INVALIDPARAMS;
        }
        wd(cpu, ARG(3), it->second.enabled ? 1 : 0);
        return DD_OK;
    }
    case M_IDirect3DDevice7_SetRenderState:
        if (ARG(2) >= 256) {
            return DDERR_INVALIDPARAMS;
        }
        target(device).rs[ARG(2)] = ARG(3);
        if (StateMask* m = recordMask(device)) {
            m->rs[ARG(2)] = true;
        }
        return DD_OK;
    case M_IDirect3DDevice7_GetRenderState:
        if (ARG(2) >= 256 || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        wd(cpu, ARG(3), st.rs[ARG(2)]);
        return DD_OK;
    case M_IDirect3DDevice7_SetTextureStageState:
        if (ARG(2) >= 8 || ARG(3) >= 32) {
            return DDERR_INVALIDPARAMS;
        }
        target(device).tss[ARG(2)][ARG(3)] = ARG(4);
        if (StateMask* m = recordMask(device)) {
            m->tss[ARG(2) * 32 + ARG(3)] = true;
        }
        return DD_OK;
    case M_IDirect3DDevice7_GetTextureStageState:
        if (ARG(2) >= 8 || ARG(3) >= 32 || !ARG(4)) {
            return DDERR_INVALIDPARAMS;
        }
        wd(cpu, ARG(4), st.tss[ARG(2)][ARG(3)]);
        return DD_OK;
    case M_IDirect3DDevice7_SetTexture:
        if (ARG(2) >= 8) {
            return DDERR_INVALIDPARAMS;
        }
        target(device).textures[ARG(2)] = ARG(3) ? lookup<Surface>(ARG(3)) ? ARG(3) : 0 : 0;
        if (StateMask* m = recordMask(device)) {
            m->textures[ARG(2)] = true;
        }
        return DD_OK;
    case M_IDirect3DDevice7_GetTexture: {
        if (ARG(2) >= 8 || !ARG(3)) {
            return DDERR_INVALIDPARAMS;
        }
        Surface* texture = lookup<Surface>(st.textures[ARG(2)]);
        if (texture) {
            texture->refs++;
        }
        wd(cpu, ARG(3), texture ? texture->slotOf(IF_IDirectDrawSurface7) : 0);
        return DD_OK;
    }
    case M_IDirect3DDevice7_BeginStateBlock:
        if (device->recording) {
            return D3DERR_INBEGINSTATEBLOCK;
        }
        device->recording = new StateBlock();
        device->recording->state = device->state;
        return DD_OK;
    case M_IDirect3DDevice7_EndStateBlock: {
        if (!device->recording) {
            return D3DERR_NOTINBEGINSTATEBLOCK;
        }
        U32 handle = device->nextBlock++;
        device->blocks[handle] = device->recording;
        device->recording = nullptr;
        if (ARG(2)) {
            wd(cpu, ARG(2), handle);
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_CreateStateBlock: {
        if (device->recording) {
            return D3DERR_INBEGINSTATEBLOCK;
        }
        StateBlock* block = new StateBlock();
        block->state = device->state;
        // TODO: D3DSBT_PIXELSTATE and D3DSBT_VERTEXSTATE capture a subset; the game uses ALL.
        block->mask.all = true;
        if (ARG(2) != D3DSBT_ALL) {
            notImplemented(id, DD_OK);
        }
        U32 handle = device->nextBlock++;
        device->blocks[handle] = block;
        if (ARG(3)) {
            wd(cpu, ARG(3), handle);
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_ApplyStateBlock:
    case M_IDirect3DDevice7_CaptureStateBlock: {
        if (device->recording) {
            return D3DERR_INBEGINSTATEBLOCK;
        }
        auto it = device->blocks.find(ARG(2));
        if (it == device->blocks.end()) {
            return D3DERR_INVALIDSTATEBLOCK;
        }
        StateBlock* block = it->second;
        if (id == M_IDirect3DDevice7_ApplyStateBlock) {
            copyMasked(device->state, block->state, block->mask);
        } else {
            copyMasked(block->state, device->state, block->mask);
        }
        return DD_OK;
    }
    case M_IDirect3DDevice7_DeleteStateBlock: {
        auto it = device->blocks.find(ARG(2));
        if (it == device->blocks.end()) {
            return D3DERR_INVALIDSTATEBLOCK;
        }
        delete it->second;
        device->blocks.erase(it);
        return DD_OK;
    }
    case M_IDirect3DDevice7_ValidateDevice:
        if (ARG(2)) {
            wd(cpu, ARG(2), 1);
        }
        return DD_OK;
    case M_IDirect3DDevice7_DrawPrimitive:
    case M_IDirect3DDevice7_DrawIndexedPrimitive:
    case M_IDirect3DDevice7_DrawPrimitiveVB:
    case M_IDirect3DDevice7_DrawIndexedPrimitiveVB:
    case M_IDirect3DDevice7_DrawPrimitiveStrided:
    case M_IDirect3DDevice7_DrawIndexedPrimitiveStrided:
        // TODO: draw (steps 2 and 3).
        device->draws++;
        return notImplemented(id, DD_OK);
    case M_IDirect3DDevice7_PreLoad:
    case M_IDirect3DDevice7_SetClipStatus:
    case M_IDirect3DDevice7_SetClipPlane:
        return DD_OK;
    }
    return notImplemented(id, DD_OK);
}

U32 call(CPU* cpu, U32 id) {
    State& s = state();
    U32 iface = id >> 7;
    U32 method = id & 0x7f;

    if (iface == IF_BW) {
        switch (id) {
        case M_BW_Register: {
            U32 count = std::min<U32>(ARG(2), D3D7_INTERFACE_COUNT - 1);
            for (U32 i = 0; i < count; i++) {
                s.vtables[i + 1] = rd(cpu, ARG(1) + 4 * i);
            }
            klog_fmt("d3d7: native DirectDraw 7 layer, %d interfaces", count);
            return DD_OK;
        }
        case M_BW_DirectDrawCreateEx:
            return directDrawCreate(cpu, ARG(2), ARG(3));
        case M_BW_GetRequest: {
            auto it = s.requests.find(cpu->thread->id);
            return it == s.requests.end() ? 4 * 1024 * 1024 : it->second;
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
        case M_BW_CreateDevice:
            return createDevice(cpu, ARG(1), ARG(2), ARG(3), ARG(4));
        }
        return notImplemented(id);
    }

    // IUnknown: the same three methods first in every interface.
    if (method == 1 || method == 2) {
        auto it = s.slots.find(ARG(1));
        if (it == s.slots.end()) {
            return 0;
        }
        Object* object = it->second;
        if (method == 1) {
            return ++object->refs;
        }
        if (!object->refs) {
            return 0;
        }
        U32 refs = object->refs - 1;
        release(object);
        return refs;
    }

    if (iface == IF_IDirect3DDevice7) {
        return deviceCall(cpu, id);
    }
    if (iface == IF_IDirect3DVertexBuffer7) {
        return vertexBufferCall(cpu, id);
    }
    if (iface == IF_IDirect3D7) {
        return d3dCall(cpu, id);
    }
    if (isDdraw(iface)) {
        return ddrawCall(cpu, id, canonical(id));
    }
    if (isSurface(iface)) {
        return surfaceCall(cpu, id, canonical(id));
    }
    return notImplemented(id);
}

} // namespace

void d3d7Call(CPU* cpu, U32 index) {
    std::lock_guard<std::recursive_mutex> lock(state().mutex);
    EAX = call(cpu, index & 0xffff);
}

#endif
