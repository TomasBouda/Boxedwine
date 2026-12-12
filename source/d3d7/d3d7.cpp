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
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <emscripten.h>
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
    // Where the newest pixels are. At most one of the two is set: the guest memory changed
    // since the last upload, or the GPU drew since the last read-back.
    bool memoryDirty = false;
    bool gpuDirty = false;
    bool uploadedKeyed = false;         // the texture has the colour key as alpha 0
    bool depthClearPending = false;     // a z-buffer cleared off the GL thread, cleared when next bound
    float pendingDepth = 1.0f;
    U32 level = 0, levels = 1;          // mip level of this surface; levels of the texture (top level)
    GLuint texture = 0, framebuffer = 0, depth = 0, boundDepth = 0;
    GLint wrapS = 0, wrapT = 0, minFilter = 0, magFilter = 0;  // texture parameters last set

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
    bool changed = true;           // the state changed since the last draw
    U32 draws = 0;
};

struct VertexBuffer : Object {
    U32 caps = 0, fvf = 0, count = 0, stride = 0;
    U32 memory = 0, size = 0;
    bool dirty = false;
    GLuint buffer = 0;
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
    KThread* glKThread = nullptr;
    XWindowPtr window;
    // GL work of other threads, run by the GL thread the next time it enters the layer.
    struct GLJob {
        const std::function<void()>* work;
        bool done;
    };
    std::deque<GLJob*> glJobs;
    std::condition_variable_any glJobsDone;
    U32 glEntries = 0;              // calls the GL thread made into the layer
    U32 glStalledAt = 0xffffffff;   // glEntries when the GL thread last did not come in time
    U32 skippedDraws = 0;
    // GL objects of things released on another thread, deleted on the GL thread.
    std::vector<GLuint> deadTextures, deadFramebuffers, deadRenderbuffers, deadBuffers;
    GLuint program = 0, blitProgram = 0, streamVertices = 0, streamIndices = 0, dummyTexture = 0;
    bool programFailed = false;
    Device* appliedDevice = nullptr;  // whose state the GL state and uniforms hold
    U32 appliedFvf = 0;
    std::vector<U8> staging;
    std::vector<U32> pixels;
    // Frame statistics, logged every 200 flips.
    double statsStart = 0, processMs = 0;
    U32 statsFrames = 0, statsCalls = 0, statsDraws = 0, statsProcessed = 0;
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
    if (surface->framebuffer) {
        s.deadFramebuffers.push_back(surface->framebuffer);
    }
    if (surface->texture) {
        s.deadTextures.push_back(surface->texture);
    }
    if (surface->depth) {
        s.deadRenderbuffers.push_back(surface->depth);
    }
    surface->framebuffer = surface->texture = surface->depth = surface->boundDepth = 0;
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
        if (vb->buffer) {
            s.deadBuffers.push_back(vb->buffer);
        }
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

// True on the host thread that owns the WebGL context.
thread_local bool onGLThreadNow = false;
// Work other threads handed the GL thread and are waiting for, readable without the state lock.
std::atomic<int> waitingGLJobs(0);
// The lock of the call this host thread is in, released while it waits for the GL thread.
thread_local std::unique_lock<std::recursive_mutex>* callLock = nullptr;

// Runs the GL work other threads posted. GL thread only, with the state locked.
void runGLJobs() {
    State& s = state();
    if (s.glJobs.empty()) {
        return;
    }
    while (!s.glJobs.empty()) {
        State::GLJob* job = s.glJobs.front();
        s.glJobs.pop_front();
        waitingGLJobs--;
        (*job->work)();
        job->done = true;
    }
    s.glJobsDone.notify_all();
}

// Runs work where the WebGL context is current. On the GL thread, or before there is a context,
// it runs here; on another thread (the game loads missions on one of its own) it is handed to the
// GL thread, which runs it the next time it enters the layer, while this thread waits with the
// state unlocked; if the GL thread is blocked in the kernel, the wake-up below lets it run the work
// there. False when the GL thread still did not come within two seconds (busy in the game's own
// code), or has not come since it last did not; the caller then does what it can in guest memory.
bool onGLThread(const std::function<void()>& work) {
    State& s = state();
    if (!s.glContext || onGLThreadNow || !callLock) {
        work();
        return true;
    }
    if (s.glStalledAt == s.glEntries) {
        return false;
    }
    State::GLJob job = {&work, false};
    s.glJobs.push_back(&job);
    waitingGLJobs++;
    // Wake the GL thread if it is blocked in the kernel (the game's main thread waiting for this
    // one); it runs the work and goes back to waiting.
    if (s.glKThread) {
        BOXEDWINE_CONDITION cond;
        {
            BOXEDWINE_CRITICAL_SECTION_WITH_MUTEX(s.glKThread->waitingCondSync);
            cond = s.glKThread->waitingCond;
        }
        if (cond) {
            BOXEDWINE_CRITICAL_SECTION_WITH_CONDITION(cond);
            BOXEDWINE_CONDITION_SIGNAL_ALL(cond);
        }
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!job.done) {
        if (s.glJobsDone.wait_until(*callLock, deadline) == std::cv_status::timeout && !job.done) {
            s.glJobs.erase(std::find(s.glJobs.begin(), s.glJobs.end(), &job));
            waitingGLJobs--;
            s.glStalledAt = s.glEntries;
            static int reports = 0;
            if (reports++ < 10) {
                klog("d3d7: the GL thread is busy, another thread's GL work is done in guest memory");
            }
            return false;
        }
    }
    return true;
}

// Makes this thread's WebGL 2 context current on the window the game handed to
// SetCooperativeLevel, the way glXCreateWindow + glXCreateContextAttribsARB + glXMakeCurrent do.
bool ensureGL(CPU* cpu, DDraw* ddraw) {
    State& s = state();
    KThread* thread = cpu->thread;
    if (s.glContext) {
        if (!onGLThreadNow) {
            static int reports = 0;
            if (reports++ < 10) {
                klog_fmt("d3d7: GL call from thread %d, the context belongs to thread %d", thread->id, s.glThread);
            }
            return false;
        }
        if (!s.deadTextures.empty()) {
            glDeleteTextures((GLsizei)s.deadTextures.size(), s.deadTextures.data());
            s.deadTextures.clear();
        }
        if (!s.deadFramebuffers.empty()) {
            glDeleteFramebuffers((GLsizei)s.deadFramebuffers.size(), s.deadFramebuffers.data());
            s.deadFramebuffers.clear();
        }
        if (!s.deadRenderbuffers.empty()) {
            glDeleteRenderbuffers((GLsizei)s.deadRenderbuffers.size(), s.deadRenderbuffers.data());
            s.deadRenderbuffers.clear();
        }
        if (!s.deadBuffers.empty()) {
            glDeleteBuffers((GLsizei)s.deadBuffers.size(), s.deadBuffers.data());
            s.deadBuffers.clear();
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
    s.glKThread = thread;
    onGLThreadNow = true;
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

// GL state cache ---------------------------------------------------------------------------------
//
// Every GL call is a call from wasm into JavaScript and WebGL, and a mission frame has hundreds of
// draws: the draw path sets state through these and only calls GL for what changed. Paths that
// are rare (blits, clears, flips, read-backs) call GL directly and invalidate the cache around.

struct GLCache {
    static const long long UNKNOWN = -1;
    long long caps[5];  // DEPTH_TEST, BLEND, CULL_FACE, SCISSOR_TEST, POLYGON_OFFSET_FILL
    long long depthFunc, depthMask, blendSrc, blendDst, cullFace, program, framebuffer, activeUnit;
    long long arrayBuffer, elementBuffer, colorMask;
    long long textures[8];
    long long attribEnabled[6];
    GLint viewport[4];
    float depthRange[2], polygonOffset[2];
    bool viewportKnown, depthRangeKnown, polygonOffsetKnown;
    struct Pointer {
        bool known;
        GLuint buffer;
        GLint size;
        GLenum type;
        GLboolean normalized;
        GLsizei stride;
        uintptr_t offset;
    } pointers[6];
    float attribValue[6][4];
    bool attribValueKnown[6];
};

GLCache glCache;
std::unordered_map<GLint, std::vector<U8>> uniformCache;  // the fixed-function program's uniforms

void invalidateGL() {
    GLCache& c = glCache;
    for (long long& v : c.caps) v = GLCache::UNKNOWN;
    c.depthFunc = c.depthMask = c.blendSrc = c.blendDst = c.cullFace = c.program = c.framebuffer = c.activeUnit =
        c.arrayBuffer = c.elementBuffer = c.colorMask = GLCache::UNKNOWN;
    for (long long& v : c.textures) v = GLCache::UNKNOWN;
    for (long long& v : c.attribEnabled) v = GLCache::UNKNOWN;
    c.viewportKnown = c.depthRangeKnown = c.polygonOffsetKnown = false;
    for (auto& p : c.pointers) p.known = false;
    for (bool& b : c.attribValueKnown) b = false;
    state().appliedDevice = nullptr;
}

void cEnable(GLenum cap, bool on) {
    int i = cap == GL_DEPTH_TEST ? 0 : cap == GL_BLEND ? 1 : cap == GL_CULL_FACE ? 2 : cap == GL_SCISSOR_TEST ? 3 : 4;
    if (glCache.caps[i] != (long long)on) {
        glCache.caps[i] = on;
        if (on) {
            glEnable(cap);
        } else {
            glDisable(cap);
        }
    }
}

#define D3D7_CACHED(name, field, call) \
    void name(long long v) { \
        if (glCache.field != v) { \
            glCache.field = v; \
            call; \
        } \
    }
D3D7_CACHED(cDepthFunc, depthFunc, glDepthFunc((GLenum)v))
D3D7_CACHED(cDepthMask, depthMask, glDepthMask((GLboolean)v))
D3D7_CACHED(cCullFace, cullFace, glCullFace((GLenum)v))
D3D7_CACHED(cUseProgram, program, glUseProgram((GLuint)v))
D3D7_CACHED(cBindFramebuffer, framebuffer, glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)v))
D3D7_CACHED(cActiveTexture, activeUnit, glActiveTexture(GL_TEXTURE0 + (GLenum)v))
D3D7_CACHED(cBindArray, arrayBuffer, glBindBuffer(GL_ARRAY_BUFFER, (GLuint)v))
D3D7_CACHED(cBindElement, elementBuffer, glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)v))
#undef D3D7_CACHED

// Binds a texture to the active unit.
void cBindTexture(GLuint texture) {
    if (glCache.activeUnit < 0 || glCache.activeUnit >= 8) {
        glCache.activeUnit = 0;
        glActiveTexture(GL_TEXTURE0);
    }
    long long& bound = glCache.textures[glCache.activeUnit];
    if (bound != (long long)texture) {
        bound = texture;
        glBindTexture(GL_TEXTURE_2D, texture);
    }
}

void cBlendFunc(GLenum src, GLenum dst) {
    if (glCache.blendSrc != (long long)src || glCache.blendDst != (long long)dst) {
        glCache.blendSrc = src;
        glCache.blendDst = dst;
        glBlendFunc(src, dst);
    }
}

void cColorMask(bool r, bool g, bool b, bool a) {
    long long v = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
    if (glCache.colorMask != v) {
        glCache.colorMask = v;
        glColorMask(r, g, b, a);
    }
}

void cViewport(GLint x, GLint y, GLint w, GLint h) {
    GLint* v = glCache.viewport;
    if (!glCache.viewportKnown || v[0] != x || v[1] != y || v[2] != w || v[3] != h) {
        v[0] = x;
        v[1] = y;
        v[2] = w;
        v[3] = h;
        glCache.viewportKnown = true;
        glViewport(x, y, w, h);
    }
}

void cDepthRange(float n, float f) {
    if (!glCache.depthRangeKnown || glCache.depthRange[0] != n || glCache.depthRange[1] != f) {
        glCache.depthRange[0] = n;
        glCache.depthRange[1] = f;
        glCache.depthRangeKnown = true;
        glDepthRangef(n, f);
    }
}

void cPolygonOffset(float factor, float units) {
    if (!glCache.polygonOffsetKnown || glCache.polygonOffset[0] != factor || glCache.polygonOffset[1] != units) {
        glCache.polygonOffset[0] = factor;
        glCache.polygonOffset[1] = units;
        glCache.polygonOffsetKnown = true;
        glPolygonOffset(factor, units);
    }
}

bool uniformChanged(GLint location, const void* data, size_t size) {
    if (location < 0) {
        return false;
    }
    std::vector<U8>& cached = uniformCache[location];
    if (cached.size() == size && !memcmp(cached.data(), data, size)) {
        return false;
    }
    cached.assign((const U8*)data, (const U8*)data + size);
    return true;
}

void u1i(GLint l, GLint v) { if (uniformChanged(l, &v, sizeof(v))) glUniform1i(l, v); }
void u1f(GLint l, float v) { if (uniformChanged(l, &v, sizeof(v))) glUniform1f(l, v); }
void u2f(GLint l, float x, float y) { float v[2] = {x, y}; if (uniformChanged(l, v, sizeof(v))) glUniform2f(l, x, y); }
void u3f(GLint l, float x, float y, float z) { float v[3] = {x, y, z}; if (uniformChanged(l, v, sizeof(v))) glUniform3f(l, x, y, z); }
void u4i(GLint l, GLint x, GLint y, GLint z, GLint w) { GLint v[4] = {x, y, z, w}; if (uniformChanged(l, v, sizeof(v))) glUniform4i(l, x, y, z, w); }
void u1iv(GLint l, GLsizei n, const GLint* v) { if (uniformChanged(l, v, 4 * n)) glUniform1iv(l, n, v); }
void u4iv(GLint l, GLsizei n, const GLint* v) { if (uniformChanged(l, v, 16 * n)) glUniform4iv(l, n, v); }
void u3fv(GLint l, GLsizei n, const float* v) { if (uniformChanged(l, v, 12 * n)) glUniform3fv(l, n, v); }
void u4fv(GLint l, GLsizei n, const float* v) { if (uniformChanged(l, v, 16 * n)) glUniform4fv(l, n, v); }
void um3(GLint l, const float* v) { if (uniformChanged(l, v, 36)) glUniformMatrix3fv(l, 1, GL_FALSE, v); }
void um4(GLint l, const float* v) { if (uniformChanged(l, v, 64)) glUniformMatrix4fv(l, 1, GL_FALSE, v); }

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

// Surfaces whose newest pixels normally live on the GPU: what Direct3D draws into.
bool isGpuSurface(const Surface* s) {
    return !s->isZ() && (s->framebuffer || (s->caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_BACKBUFFER |
                                                         DDSCAPS_FLIP | DDSCAPS_3DDEVICE)));
}

// The surface that owns the GL texture: the top of a mip chain.
Surface* topLevel(Surface* s) {
    return (s->caps2 & DDSCAPS2_MIPMAPSUBLEVEL) && s->owner ? s->owner : s;
}

bool surfaceMemory(CPU* cpu, Surface* surface, U32* result);

// Pixel conversion between a DirectDraw pixel format and RGBA8 (R in the low byte).
struct Converter {
    U32 mask[4], shift[4], max[4];
    U32 bytes;
    bool bgra;  // 32-bit A8R8G8B8 or X8R8G8B8

    explicit Converter(const PixelFormat& f) {
        U32 masks[4] = {f.r, f.g, f.b, (f.flags & DDPF_ALPHAPIXELS) || f.a ? f.a : 0};
        for (int i = 0; i < 4; i++) {
            mask[i] = masks[i];
            shift[i] = 0;
            if (mask[i]) {
                while (!(mask[i] & (1u << shift[i]))) {
                    shift[i]++;
                }
            }
            max[i] = mask[i] >> shift[i];
        }
        bytes = (f.bits + 7) / 8;
        bgra = bytes == 4 && f.r == 0xff0000 && f.g == 0xff00 && f.b == 0xff && (!mask[3] || mask[3] == 0xff000000);
    }
    U32 toRGBA(U32 p) const {
        if (bgra) {
            return ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff) | (mask[3] ? (p & 0xff000000) : 0xff000000);
        }
        U32 out = 0;
        for (int i = 0; i < 4; i++) {
            U32 v = max[i] ? ((p & mask[i]) >> shift[i]) * 255 / max[i] : (i == 3 ? 255 : 0);
            out |= v << (8 * i);
        }
        return out;
    }
    U32 fromRGBA(U32 rgba) const {
        if (bgra) {
            return ((rgba & 0xff) << 16) | (rgba & 0xff00) | ((rgba >> 16) & 0xff) | (rgba & 0xff000000);
        }
        U32 out = 0;
        for (int i = 0; i < 4; i++) {
            if (max[i]) {
                U32 v = (rgba >> (8 * i)) & 0xff;
                out |= ((v * max[i] + 127) / 255) << shift[i];
            }
        }
        return out;
    }
};

void ensureTexture(Surface* top) {
    if (top->texture) {
        return;
    }
    glGenTextures(1, &top->texture);
    cBindTexture(top->texture);
    glTexStorage2D(GL_TEXTURE_2D, top->levels, GL_RGBA8, top->width, top->height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, top->levels - 1);
    top->wrapS = top->wrapT = top->minFilter = top->magFilter = 0;
}

// Sets the sampling parameters of the bound texture of a top-level surface when they change.
void setSampler(Surface* top, GLint wrapS, GLint wrapT, GLint minFilter, GLint magFilter) {
    if (top->wrapS != wrapS) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
        top->wrapS = wrapS;
    }
    if (top->wrapT != wrapT) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
        top->wrapT = wrapT;
    }
    if (top->minFilter != minFilter) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minFilter);
        top->minFilter = minFilter;
    }
    if (top->magFilter != magFilter) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magFilter);
        top->magFilter = magFilter;
    }
}

// Copies the guest memory of one level into the texture, the colour key as alpha 0 if asked.
void upload(CPU* cpu, Surface* top, Surface* level, bool keyed) {
    State& s = state();
    U32 w = level->width, h = level->height, bpp = level->bytesPerPixel();
    Converter conv(level->format);
    const Surface* keySource = level->hasSrcKey ? level : top;
    U32 keyLow = keySource->srcKey[0], keyHigh = keySource->srcKey[1];
    U32 valueMask = bpp >= 4 ? 0xffffffff : (1u << (bpp * 8)) - 1;
    keyLow &= valueMask;
    keyHigh &= valueMask;
    s.pixels.resize(w * h);
    s.staging.resize(w * bpp + 4);
    for (U32 y = 0; y < h; y++) {
        cpu->memory->memcpy(s.staging.data(), level->memory + y * level->pitch, w * bpp);
        U32* out = &s.pixels[y * w];
        const U8* in = s.staging.data();
        for (U32 x = 0; x < w; x++, in += bpp) {
            U32 p = 0;
            memcpy(&p, in, bpp);
            U32 rgba = conv.toRGBA(p);
            if (keyed && p >= keyLow && p <= keyHigh) {
                rgba &= 0x00ffffff;
            }
            out[x] = rgba;
        }
    }
    cBindTexture(top->texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, level->level, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s.pixels.data());
}

// Brings the texture of a surface and its mip levels up to date with guest memory and returns
// it. Uploads leave it bound to the active unit. GL thread only.
GLuint syncToGpu(CPU* cpu, Surface* surface, bool keyed) {
    Surface* top = topLevel(surface);
    ensureTexture(top);
    bool key = keyed && top->hasSrcKey;
    auto sync = [&](Surface* level) {
        if (level->memory && !level->gpuDirty && (level->memoryDirty || level->uploadedKeyed != key)) {
            upload(cpu, top, level, key);
            level->memoryDirty = false;
            level->uploadedKeyed = key;
        }
    };
    sync(top);
    for (Surface* level : top->owned) {
        if (level->caps2 & DDSCAPS2_MIPMAPSUBLEVEL) {
            sync(level);
        }
    }
    return top->texture;
}

// Copies what the GPU drew into the guest memory of the surface. GL thread only.
void readBack(CPU* cpu, Surface* surface) {
    State& s = state();
    U32 w = surface->width, h = surface->height, bpp = surface->bytesPerPixel();
    s.pixels.resize(w * h);
    invalidateGL();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, surface->framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s.pixels.data());
    invalidateGL();
    Converter conv(surface->format);
    s.staging.resize(w * bpp + 4);
    for (U32 y = 0; y < h; y++) {
        const U32* in = &s.pixels[y * w];
        U8* out = s.staging.data();
        for (U32 x = 0; x < w; x++, out += bpp) {
            U32 p = conv.fromRGBA(in[x]);
            memcpy(out, &p, bpp);
        }
        cpu->memory->memcpy(surface->memory + y * surface->pitch, s.staging.data(), w * bpp);
    }
}

// Brings guest memory up to date with what the GPU drew. False: EAX is in *result.
bool syncToMemory(CPU* cpu, Surface* surface, U32* result) {
    if (!surfaceMemory(cpu, surface, result)) {
        return false;
    }
    if (surface->gpuDirty) {
        bool read = false;
        if (surface->framebuffer) {
            onGLThread([&] {
                if (ensureGL(cpu, surface->ddraw)) {
                    readBack(cpu, surface);
                    read = true;
                }
            });
        }
        if (!read) {
            static int reports = 0;
            if (reports++ < 10) {
                klog_fmt("d3d7: cannot read back a %dx%d surface on thread %d", surface->width, surface->height,
                         cpu->thread->id);
            }
        }
        surface->gpuDirty = false;
    }
    return true;
}

// Binds the surface as GL_FRAMEBUFFER with its attached z-buffer, its guest memory uploaded first.
bool bindTarget(CPU* cpu, Surface* surface) {
    syncToGpu(cpu, surface, false);
    bool changed = false;
    if (!surface->framebuffer) {
        changed = true;
        glGenFramebuffers(1, &surface->framebuffer);
        cBindFramebuffer(surface->framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface->texture, 0);
        surface->boundDepth = 0;
        if (!surface->format.a && !surface->memory) {
            // No alpha channel: what blending reads as the destination alpha is 1.
            cEnable(GL_SCISSOR_TEST, false);
            cColorMask(false, false, false, true);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            cColorMask(true, true, true, true);
        }
    } else {
        cBindFramebuffer(surface->framebuffer);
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
        changed = true;
    }
    if (z && depth && z->depthClearPending) {
        z->depthClearPending = false;
        cEnable(GL_SCISSOR_TEST, false);
        cDepthMask(GL_TRUE);
        glClearDepthf(z->pendingDepth);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    if (changed) {
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            klog_fmt("d3d7: framebuffer %dx%d incomplete: %x", surface->width, surface->height, status);
            return false;
        }
    }
    return true;
}

// Shaders -------------------------------------------------------------------------------------

// The fixed-function pipeline of Direct3D 7 as one shader driven by uniforms: pre-transformed
// or transformed vertices, lights, vertex and table fog, two texture stages, alpha test.
const char* vertexShader = R"(#version 300 es
precision highp float;
precision highp int;
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec4 a_diffuse;
layout(location = 3) in vec4 a_specular;
layout(location = 4) in vec4 a_tex0;
layout(location = 5) in vec4 a_tex1;
uniform bool u_rhw;
uniform vec2 u_rtSize;
uniform vec2 u_vpSize;
uniform mat4 u_wvp;
uniform mat4 u_wv;
uniform mat3 u_normalMatrix;
uniform bool u_normalize;
uniform bool u_lighting;
uniform bool u_hasDiffuse;
uniform bool u_hasSpecular;
uniform vec4 u_matDiffuse;
uniform vec4 u_matAmbient;
uniform vec4 u_matSpecular;
uniform vec4 u_matEmissive;
uniform float u_matPower;
uniform ivec4 u_matSource;
uniform vec4 u_ambient;
uniform int u_lightCount;
uniform int u_lightType[8];
uniform vec4 u_lightDiffuse[8];
uniform vec4 u_lightSpecular[8];
uniform vec4 u_lightAmbient[8];
uniform vec3 u_lightPosition[8];
uniform vec3 u_lightDirection[8];
uniform vec4 u_lightAtten[8];
uniform vec3 u_lightSpot[8];
uniform bool u_specularLight;
uniform bool u_localViewer;
uniform int u_fogMode;
uniform vec3 u_fogParams;
uniform bool u_rangeFog;
out vec4 v_diffuse;
out vec4 v_specular;
out vec4 v_tex0;
out vec4 v_tex1;
out float v_fog;

vec4 source(int which, vec4 material, vec4 diffuse, vec4 specular) {
    if (which == 1 && u_hasDiffuse) return diffuse;
    if (which == 2 && u_hasSpecular) return specular;
    return material;
}

void main() {
    vec4 diffuse = u_hasDiffuse ? a_diffuse.bgra : vec4(1.0);
    vec4 specular = u_hasSpecular ? a_specular.bgra : vec4(0.0, 0.0, 0.0, 1.0);
    float depth;
    v_diffuse = diffuse;
    v_specular = specular;
    if (u_rhw) {
        float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;
        vec2 ndc = (a_pos.xy + 0.5) * 2.0 / u_rtSize - 1.0;
        gl_Position = vec4(ndc * w, (a_pos.z * 2.0 - 1.0) * w, w);
        depth = w;
    } else {
        vec4 p = vec4(a_pos.xyz, 1.0);
        vec4 clip = u_wvp * p;
        gl_Position = vec4(clip.x + clip.w / u_vpSize.x, -clip.y + clip.w / u_vpSize.y, 2.0 * clip.z - clip.w, clip.w);
        vec3 eye = (u_wv * p).xyz;
        depth = u_rangeFog ? length(eye) : abs(eye.z);
        if (u_lighting) {
            vec3 n = u_normalMatrix * a_normal;
            if (u_normalize) {
                float len = length(n);
                n = len > 0.0 ? n / len : n;
            }
            vec4 md = source(u_matSource.x, u_matDiffuse, diffuse, specular);
            vec4 ma = source(u_matSource.y, u_matAmbient, diffuse, specular);
            vec4 ms = source(u_matSource.z, u_matSpecular, diffuse, specular);
            vec4 me = source(u_matSource.w, u_matEmissive, diffuse, specular);
            vec3 ambient = u_ambient.rgb;
            vec3 lit = vec3(0.0);
            vec3 shine = vec3(0.0);
            vec3 toEye = u_localViewer ? normalize(-eye) : vec3(0.0, 0.0, -1.0);
            for (int i = 0; i < 8; i++) {
                if (i >= u_lightCount) break;
                vec3 l;
                float att = 1.0;
                if (u_lightType[i] == 3) {
                    l = -u_lightDirection[i];
                } else {
                    vec3 d = u_lightPosition[i] - eye;
                    float dist = length(d);
                    l = d / max(dist, 1e-6);
                    if (dist > u_lightAtten[i].x) continue;
                    att = 1.0 / max(u_lightAtten[i].y + u_lightAtten[i].z * dist + u_lightAtten[i].w * dist * dist, 1e-6);
                    if (u_lightType[i] == 2) {
                        float rho = dot(-l, u_lightDirection[i]);
                        vec3 spot = u_lightSpot[i];
                        if (rho <= spot.y) att = 0.0;
                        else if (rho < spot.x) att *= pow((rho - spot.y) / max(spot.x - spot.y, 1e-6), spot.z);
                    }
                }
                ambient += u_lightAmbient[i].rgb * att;
                float nl = max(dot(n, l), 0.0);
                lit += u_lightDiffuse[i].rgb * nl * att;
                if (u_specularLight && nl > 0.0) {
                    vec3 h = normalize(l + toEye);
                    shine += u_lightSpecular[i].rgb * pow(max(dot(n, h), 0.0), u_matPower) * att;
                }
            }
            v_diffuse = clamp(vec4(me.rgb + ambient * ma.rgb + lit * md.rgb, md.a), 0.0, 1.0);
            v_specular = clamp(vec4(shine * ms.rgb, specular.a), 0.0, 1.0);
        }
    }
    float fog = 1.0;
    if (u_fogMode == 1) {
        fog = specular.a;
    } else if (u_fogMode == 2) {
        fog = exp(-u_fogParams.z * depth);
    } else if (u_fogMode == 3) {
        float f = u_fogParams.z * depth;
        fog = exp(-f * f);
    } else if (u_fogMode == 4) {
        fog = (u_fogParams.y - depth) / (u_fogParams.y - u_fogParams.x);
    }
    v_fog = clamp(fog, 0.0, 1.0);
    v_tex0 = a_tex0;
    v_tex1 = a_tex1;
}
)";

const char* fragmentShader = R"(#version 300 es
precision highp float;
precision highp int;
in vec4 v_diffuse;
in vec4 v_specular;
in vec4 v_tex0;
in vec4 v_tex1;
in float v_fog;
uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
uniform ivec4 u_color[2];
uniform ivec4 u_alpha[2];
uniform vec4 u_tfactor;
uniform bool u_specularAdd;
uniform bool u_fog;
uniform vec3 u_fogColor;
uniform int u_alphaFunc;
uniform float u_alphaRef;
uniform bool u_colorKey;
out vec4 o_color;

vec4 arg(int a, vec4 current, vec4 tex) {
    vec4 v;
    int sel = a & 15;
    if (sel == 0) v = v_diffuse;
    else if (sel == 1) v = current;
    else if (sel == 2) v = tex;
    else if (sel == 3) v = u_tfactor;
    else if (sel == 4) v = v_specular;
    else v = vec4(1.0);
    if ((a & 16) != 0) v = vec4(1.0) - v;
    if ((a & 32) != 0) v = vec4(v.a);
    return v;
}

vec4 combine(int op, vec4 a1, vec4 a2, vec4 current, vec4 tex) {
    switch (op) {
    case 3: return a2;
    case 4: return a1 * a2;
    case 5: return a1 * a2 * 2.0;
    case 6: return a1 * a2 * 4.0;
    case 7: return a1 + a2;
    case 8: return a1 + a2 - 0.5;
    case 9: return (a1 + a2 - 0.5) * 2.0;
    case 10: return a1 - a2;
    case 11: return a1 + a2 - a1 * a2;
    case 12: return mix(a2, a1, v_diffuse.a);
    case 13: return mix(a2, a1, tex.a);
    case 14: return mix(a2, a1, u_tfactor.a);
    case 15: return a1 + a2 * (1.0 - tex.a);
    case 16: return mix(a2, a1, current.a);
    case 18: return vec4(a1.rgb + a1.a * a2.rgb, a1.a);
    case 19: return vec4(a1.rgb * a2.rgb + a1.a, a1.a);
    case 20: return vec4((1.0 - a1.a) * a2.rgb + a1.rgb, a1.a);
    case 21: return vec4((1.0 - a1.rgb) * a2.rgb + a1.a, a1.a);
    case 24: return vec4(clamp(4.0 * dot(a1.rgb - 0.5, a2.rgb - 0.5), 0.0, 1.0));
    default: return a1;
    }
}

vec4 stage(int i, vec4 current, vec4 tex) {
    ivec4 c = u_color[i];
    ivec4 a = u_alpha[i];
    vec4 rgb = combine(c.x, arg(c.y, current, tex), arg(c.z, current, tex), current, tex);
    float alpha;
    if (c.x == 24) alpha = rgb.a;
    else if (a.x == 1) alpha = current.a;
    else alpha = combine(a.x, arg(a.y, current, tex), arg(a.z, current, tex), current, tex).a;
    return clamp(vec4(rgb.rgb, alpha), 0.0, 1.0);
}

void main() {
    vec4 current = v_diffuse;
    if (u_color[0].x != 1) {
        vec4 tex = texture(u_tex0, u_color[0].w == 0 ? v_tex0.xy : v_tex1.xy);
        if (u_colorKey && tex.a < 0.5) discard;
        current = stage(0, current, tex);
        if (u_color[1].x != 1) {
            vec4 tex1 = texture(u_tex1, u_color[1].w == 0 ? v_tex0.xy : v_tex1.xy);
            current = stage(1, current, tex1);
        }
    }
    if (u_specularAdd) current.rgb = min(current.rgb + v_specular.rgb, vec3(1.0));
    if (u_fog) current.rgb = mix(u_fogColor, current.rgb, v_fog);
    float a = current.a;
    float r = u_alphaRef;
    bool pass = true;
    if (u_alphaFunc == 1) pass = false;
    else if (u_alphaFunc == 2) pass = a < r;
    else if (u_alphaFunc == 3) pass = abs(a - r) < 0.5 / 255.0;
    else if (u_alphaFunc == 4) pass = a <= r;
    else if (u_alphaFunc == 5) pass = a > r;
    else if (u_alphaFunc == 6) pass = abs(a - r) >= 0.5 / 255.0;
    else if (u_alphaFunc == 7) pass = a >= r;
    if (!pass) discard;
    o_color = current;
}
)";

const char* blitVertexShader = R"(#version 300 es
layout(location = 0) in vec2 a_pos;
layout(location = 4) in vec2 a_tex;
out vec2 v_tex;
void main() {
    v_tex = a_tex;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

const char* blitFragmentShader = R"(#version 300 es
precision highp float;
uniform sampler2D u_tex;
uniform bool u_keyed;
uniform float u_lod;
in vec2 v_tex;
out vec4 o_color;
void main() {
    vec4 c = textureLod(u_tex, v_tex, u_lod);
    if (u_keyed && c.a < 0.5) discard;
    o_color = c;
}
)";

#define D3D7_UNIFORMS(X) \
    X(u_rhw) X(u_rtSize) X(u_vpSize) X(u_wvp) X(u_wv) X(u_normalMatrix) X(u_normalize) X(u_lighting) X(u_hasDiffuse) X(u_hasSpecular) \
    X(u_matDiffuse) X(u_matAmbient) X(u_matSpecular) X(u_matEmissive) X(u_matPower) X(u_matSource) X(u_ambient) \
    X(u_lightCount) X(u_lightType) X(u_lightDiffuse) X(u_lightSpecular) X(u_lightAmbient) X(u_lightPosition) \
    X(u_lightDirection) X(u_lightAtten) X(u_lightSpot) X(u_specularLight) X(u_localViewer) X(u_fogMode) \
    X(u_fogParams) X(u_rangeFog) X(u_tex0) X(u_tex1) X(u_color) X(u_alpha) X(u_tfactor) X(u_specularAdd) X(u_fog) \
    X(u_fogColor) X(u_alphaFunc) X(u_alphaRef) X(u_colorKey)

struct Locations {
#define D3D7_LOCATION(name) GLint name = -1;
    D3D7_UNIFORMS(D3D7_LOCATION)
#undef D3D7_LOCATION
    GLint blitTex = -1, blitKeyed = -1, blitLod = -1;
};

Locations loc;

GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        klog_fmt("d3d7: shader does not compile: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint linkProgram(const char* vs, const char* fs) {
    GLuint v = compileShader(GL_VERTEX_SHADER, vs);
    GLuint f = compileShader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) {
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glLinkProgram(program);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetProgramInfoLog(program, sizeof(log) - 1, nullptr, log);
        klog_fmt("d3d7: shader does not link: %s", log);
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

bool ensurePrograms() {
    State& s = state();
    if (s.program) {
        return true;
    }
    if (s.programFailed) {
        return false;
    }
    s.program = linkProgram(vertexShader, fragmentShader);
    s.blitProgram = linkProgram(blitVertexShader, blitFragmentShader);
    if (!s.program || !s.blitProgram) {
        s.programFailed = true;
        s.program = 0;
        return false;
    }
#define D3D7_LOCATION(name) loc.name = glGetUniformLocation(s.program, #name);
    D3D7_UNIFORMS(D3D7_LOCATION)
#undef D3D7_LOCATION
    loc.blitTex = glGetUniformLocation(s.blitProgram, "u_tex");
    loc.blitKeyed = glGetUniformLocation(s.blitProgram, "u_keyed");
    loc.blitLod = glGetUniformLocation(s.blitProgram, "u_lod");
    glUseProgram(s.program);
    glUniform1i(loc.u_tex0, 0);
    glUniform1i(loc.u_tex1, 1);
    glUseProgram(s.blitProgram);
    glUniform1i(loc.blitTex, 0);
    glGenBuffers(1, &s.streamVertices);
    glGenBuffers(1, &s.streamIndices);
    glGenTextures(1, &s.dummyTexture);
    glBindTexture(GL_TEXTURE_2D, s.dummyTexture);
    const U32 black = 0xff000000;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    invalidateGL();
    uniformCache.clear();
    klog("d3d7: shaders ready");
    return true;
}

struct Rect {
    S32 left, top, right, bottom;
    S32 width() const { return right - left; }
    S32 height() const { return bottom - top; }
    bool empty() const { return right <= left || bottom <= top; }
};

Rect readRect(CPU* cpu, U32 address, const Surface* surface) {
    if (!address) {
        return {0, 0, (S32)surface->width, (S32)surface->height};
    }
    return {(S32)rd(cpu, address), (S32)rd(cpu, address + 4), (S32)rd(cpu, address + 8), (S32)rd(cpu, address + 12)};
}

// Copies a rectangle of one surface onto another on the GPU, stretched, with the source colour
// key as transparency if asked.
U32 gpuBltOnGL(CPU* cpu, Surface* dst, const Rect& d, Surface* src, const Rect& r, bool keyed) {
    State& s = state();
    if (!ensureGL(cpu, dst->ddraw) || !ensurePrograms()) {
        return DDERR_GENERIC;
    }
    if (topLevel(src) == dst) {
        // TODO: copies within one surface.
        return notImplemented(M_IDirectDrawSurface7_Blt, DD_OK);
    }
    invalidateGL();
    cActiveTexture(0);
    Surface* top = topLevel(src);
    GLuint texture = syncToGpu(cpu, src, keyed);
    if (!bindTarget(cpu, dst)) {
        return DDERR_GENERIC;
    }
    glViewport(0, 0, dst->width, dst->height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, dst->format.a ? GL_TRUE : GL_FALSE);
    glUseProgram(s.blitProgram);
    glBindTexture(GL_TEXTURE_2D, texture);
    bool stretch = d.width() != r.width() || d.height() != r.height();
    GLint filter = stretch ? GL_LINEAR : GL_NEAREST;
    setSampler(top, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE,
               src->level ? (stretch ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : filter, filter);
    glUniform1i(loc.blitKeyed, keyed && top->hasSrcKey ? 1 : 0);
    glUniform1f(loc.blitLod, (float)src->level);
    float w = (float)dst->width, h = (float)dst->height, sw = (float)src->width, sh = (float)src->height;
    float x0 = d.left * 2 / w - 1, x1 = d.right * 2 / w - 1, y0 = d.top * 2 / h - 1, y1 = d.bottom * 2 / h - 1;
    float u0 = r.left / sw, u1 = r.right / sw, v0 = r.top / sh, v1 = r.bottom / sh;
    float quad[16] = {x0, y0, u0, v0, x1, y0, u1, v0, x0, y1, u0, v1, x1, y1, u1, v1};
    glBindBuffer(GL_ARRAY_BUFFER, s.streamVertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STREAM_DRAW);
    for (GLuint i = 0; i < 6; i++) {
        glDisableVertexAttribArray(i);
    }
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void*)0);
    glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, 16, (void*)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    dst->gpuDirty = true;
    invalidateGL();
    return DD_OK;
}

const U32 BLT_IN_MEMORY = 0xffffffff;

// BLT_IN_MEMORY when the GL thread is busy: the caller copies in guest memory instead.
U32 gpuBlt(CPU* cpu, Surface* dst, const Rect& d, Surface* src, const Rect& r, bool keyed) {
    U32 result = DDERR_GENERIC;
    if (!onGLThread([&] { result = gpuBltOnGL(cpu, dst, d, src, r, keyed); })) {
        return BLT_IN_MEMORY;
    }
    return result;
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
    if (mips) {
        chain[0]->levels = (U32)chain.size();
        for (U32 i = 0; i < chain.size(); i++) {
            chain[i]->level = i;
        }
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
    if (surface->isZ()) {
        // TODO: the depth values; the game does not read them.
        if (!surfaceMemory(cpu, surface, &result)) {
            return result;
        }
    } else if (!syncToMemory(cpu, surface, &result)) {
        return result;
    }
    U32 offset = 0;
    if (rect) {
        offset = rd(cpu, rect + 4) * surface->pitch + rd(cpu, rect) * surface->bytesPerPixel();
    }
    writeSurfaceDesc(cpu, desc, surface, usesDesc2(iface));
    wd(cpu, desc + SD_FLAGS, rd(cpu, desc + SD_FLAGS) | DDSD_LPSURFACE);
    wd(cpu, desc + SD_SURFACE, surface->memory + offset);
    surface->locks++;
    if (!(flags & DDLOCK_READONLY) && !surface->isZ()) {
        surface->memoryDirty = true;
    }
    return DD_OK;
}

U32 fillMemory(CPU* cpu, Surface* target, Rect r, U32 colour);

U32 colorFillOnGL(CPU* cpu, Surface* target, U32 rect, U32 colour, bool gpu) {
    Rect r = readRect(cpu, rect, target);
    if (!gpu) {
        return fillMemory(cpu, target, r, colour);
    }
    r.left = std::max(r.left, 0);
    r.top = std::max(r.top, 0);
    r.right = std::min(r.right, (S32)target->width);
    r.bottom = std::min(r.bottom, (S32)target->height);
    if (r.empty()) {
        return DD_OK;
    }
    {
        if (!ensureGL(cpu, target->ddraw)) {
            return DDERR_GENERIC;
        }
        invalidateGL();
        if (!bindTarget(cpu, target)) {
            return DDERR_GENERIC;
        }
        glEnable(GL_SCISSOR_TEST);
        glScissor(r.left, r.top, r.width(), r.height());
        const PixelFormat& f = target->format;
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(channel(colour, f.r), channel(colour, f.g), channel(colour, f.b), f.a ? channel(colour, f.a) : 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        target->gpuDirty = true;
        invalidateGL();
        return DD_OK;
    }
}

// Fills a rectangle of the surface's guest memory with a colour in its pixel format.
U32 fillMemory(CPU* cpu, Surface* target, Rect r, U32 colour) {
    r.left = std::max(r.left, 0);
    r.top = std::max(r.top, 0);
    r.right = std::min(r.right, (S32)target->width);
    r.bottom = std::min(r.bottom, (S32)target->height);
    if (r.empty()) {
        return DD_OK;
    }
    U32 result;
    if (!syncToMemory(cpu, target, &result)) {
        return result;
    }
    U32 bpp = target->bytesPerPixel();
    std::vector<U8> row(r.width() * bpp);
    for (S32 x = 0; x < r.width(); x++) {
        memcpy(&row[x * bpp], &colour, bpp);
    }
    for (S32 y = r.top; y < r.bottom; y++) {
        cpu->memory->memcpy(target->memory + y * target->pitch + r.left * bpp, row.data(), (U32)row.size());
    }
    target->memoryDirty = true;
    return DD_OK;
}

U32 colorFill(CPU* cpu, Surface* target, U32 rect, U32 colour) {
    if (!isGpuSurface(target)) {
        return colorFillOnGL(cpu, target, rect, colour, false);  // in guest memory
    }
    U32 result = DDERR_GENERIC;
    if (!onGLThread([&] { result = colorFillOnGL(cpu, target, rect, colour, true); })) {
        return colorFillOnGL(cpu, target, rect, colour, false);
    }
    return result;
}

// Blt without a fill: on the GPU when the destination is drawn by Direct3D, else in guest
// memory (the same pixel size, stretched with the nearest pixels).
U32 copyBlt(CPU* cpu, Surface* dst, U32 dstRect, Surface* src, U32 srcRect, U32 flags, U32 fx) {
    Rect d = readRect(cpu, dstRect, dst), r = readRect(cpu, srcRect, src);
    if (d.empty() || r.empty()) {
        return DD_OK;
    }
    bool keyed = (flags & (DDBLT_KEYSRC | DDBLT_KEYSRCOVERRIDE)) != 0;
    if (isGpuSurface(dst)) {
        if (flags & DDBLT_KEYSRCOVERRIDE) {
            // TODO: a key given with the call; the game sets keys on its surfaces.
            notImplemented(M_IDirectDrawSurface7_Blt, DD_OK);
        }
        U32 result = gpuBlt(cpu, dst, d, src, r, keyed);
        if (result != BLT_IN_MEMORY) {
            return result;
        }
    }
    if (dst->bytesPerPixel() != src->bytesPerPixel()) {
        // TODO: conversions between pixel formats.
        return notImplemented(M_IDirectDrawSurface7_Blt, DD_OK);
    }
    U32 result;
    if (!syncToMemory(cpu, src, &result) || !syncToMemory(cpu, dst, &result)) {
        return result;
    }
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
    // Clip the source rectangle to the source and the destination rows and columns to the destination.
    r.right = std::min(r.right, (S32)src->width);
    r.bottom = std::min(r.bottom, (S32)src->height);
    r.left = std::max(r.left, 0);
    r.top = std::max(r.top, 0);
    if (r.empty()) {
        return DD_OK;
    }
    std::vector<U8> srcRow(r.width() * bpp), dstRow(d.width() * bpp);
    S32 x0 = std::max(0, -d.left), x1 = std::min(d.width(), (S32)dst->width - d.left);
    if (x1 <= x0) {
        return DD_OK;
    }
    for (S32 y = d.top; y < d.bottom; y++) {
        if (y < 0 || y >= (S32)dst->height) {
            continue;
        }
        S32 sy = r.top + (S32)((long long)(y - d.top) * r.height() / d.height());
        cpu->memory->memcpy(srcRow.data(), src->memory + sy * src->pitch + r.left * bpp, (U32)srcRow.size());
        U32 dstAddress = dst->memory + y * dst->pitch + (d.left + x0) * bpp;
        U32 length = (x1 - x0) * bpp;
        if (keyed) {
            cpu->memory->memcpy(&dstRow[x0 * bpp], dstAddress, length);
        }
        for (S32 x = x0; x < x1; x++) {
            S32 sx = (S32)((long long)x * r.width() / d.width());
            U32 pixel = 0;
            memcpy(&pixel, &srcRow[sx * bpp], bpp);
            if (keyed && (pixel & mask) >= (keyLow & mask) && (pixel & mask) <= (keyHigh & mask)) {
                continue;
            }
            memcpy(&dstRow[x * bpp], &pixel, bpp);
        }
        cpu->memory->memcpy(dstAddress, &dstRow[x0 * bpp], length);
    }
    dst->memoryDirty = true;
    return DD_OK;
}

// Swaps what two surfaces hold, as Flip does with the buffers of a flip chain.
void swapContents(Surface* a, Surface* b) {
    std::swap(a->texture, b->texture);
    std::swap(a->framebuffer, b->framebuffer);
    std::swap(a->boundDepth, b->boundDepth);
    std::swap(a->memory, b->memory);
    std::swap(a->memorySize, b->memorySize);
    std::swap(a->memoryDirty, b->memoryDirty);
    std::swap(a->gpuDirty, b->gpuDirty);
    std::swap(a->uploadedKeyed, b->uploadedKeyed);
    std::swap(a->wrapS, b->wrapS);
    std::swap(a->wrapT, b->wrapT);
    std::swap(a->minFilter, b->minFilter);
    std::swap(a->magFilter, b->magFilter);
}

// The back buffer becomes the front buffer and is shown; the old front buffer becomes the
// last back buffer.
U32 flipOnGL(CPU* cpu, Surface* primary) {
    if (!(primary->caps & DDSCAPS_FLIP) || primary->owner) {
        return DDERR_NOTFLIPPABLE;
    }
    std::vector<Surface*> chain{primary};
    for (Surface* s : primary->owned) {
        if (s->caps & DDSCAPS_FLIP) {
            chain.push_back(s);
        }
    }
    if (chain.size() < 2) {
        return DDERR_NOTFLIPPABLE;
    }
    State& s = state();
    if (!ensureGL(cpu, primary->ddraw)) {
        return DDERR_GENERIC;
    }
    for (U32 i = 0; i + 1 < chain.size(); i++) {
        swapContents(chain[i], chain[i + 1]);
    }
    invalidateGL();
    if (!bindTarget(cpu, primary)) {
        return DDERR_GENERIC;
    }
    S32 width = s.window->width(), height = s.window->height();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, primary->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, primary->width, primary->height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    KNativeSystem::getOpenGL()->glSwapBuffers(s.glKThread, s.window);
    invalidateGL();
    double now = emscripten_get_now();
    if (!s.statsStart) {
        s.statsStart = now;
    } else if (++s.statsFrames == 200) {
        double ms = now - s.statsStart, f = s.statsFrames;
        klog_fmt("d3d7: %d frames in %d ms, %.1f fps; a frame %.1f ms, %.1f ms of it in ProcessVertices, %d calls, "
                 "%d draws, %d vertices processed",
                 s.statsFrames, (int)ms, f * 1000 / ms, ms / f, s.processMs / f, (int)(s.statsCalls / f),
                 (int)(s.statsDraws / f), (int)(s.statsProcessed / f));
        s.statsStart = now;
        s.statsFrames = s.statsCalls = s.statsDraws = s.statsProcessed = 0;
        s.processMs = 0;
    }
    return DD_OK;
}

U32 flip(CPU* cpu, Surface* primary) {
    U32 result = DDERR_GENERIC;
    onGLThread([&] { result = flipOnGL(cpu, primary); });
    return result;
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
        if (surface->memory && !surface->gpuDirty) {
            surface->memoryDirty = true;  // the key goes into the texture as alpha
        }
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

struct Device;
U32 processVertices(CPU* cpu, VertexBuffer* dst, U32 op, U32 dstIndex, U32 count, VertexBuffer* src, U32 srcIndex,
                    Device* device);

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
    {
        double start = emscripten_get_now();
        U32 result = processVertices(cpu, vb, ARG(2), ARG(3), ARG(4), lookup<VertexBuffer>(ARG(5)), ARG(6),
                                     lookup<Device>(ARG(7)));
        state().processMs += emscripten_get_now() - start;
        state().statsProcessed += ARG(4);
        return result;
    }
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

U32 clearOnGL(CPU* cpu, Device* device, U32 count, U32 rects, U32 flags, U32 colour, U32 zBits, U32 stencil) {
    Surface* rt = device->target;
    if (!ensureGL(cpu, device->ddraw)) {
        return DDERR_GENERIC;
    }
    invalidateGL();
    if (!bindTarget(cpu, rt)) {
        return DDERR_GENERIC;
    }
    GLbitfield mask = 0;
    if (flags & D3DCLEAR_TARGET) {
        glClearColor(((colour >> 16) & 0xff) / 255.0f, ((colour >> 8) & 0xff) / 255.0f, (colour & 0xff) / 255.0f,
                     rt->format.a ? ((colour >> 24) & 0xff) / 255.0f : 1.0f);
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
            if (x2 > x1 && y2 > y1) {
                glScissor(x1, y1, x2 - x1, y2 - y1);
                glClear(mask);
            }
        }
    }
    glDisable(GL_SCISSOR_TEST);
    if (flags & D3DCLEAR_TARGET) {
        rt->gpuDirty = true;
    }
    invalidateGL();
    return DD_OK;
}

// Clear off the GL thread when it is busy: the colour into guest memory, the z-buffer when the
// target is next bound (the whole of it).
U32 clearInMemory(CPU* cpu, Device* device, U32 count, U32 rects, U32 flags, U32 colour, U32 zBits) {
    Surface* rt = device->target;
    if (flags & D3DCLEAR_TARGET) {
        U32 rgba = ((colour >> 16) & 0xff) | (colour & 0xff00) | ((colour & 0xff) << 16) | (colour & 0xff000000);
        U32 pixel = Converter(rt->format).fromRGBA(rgba);
        const U32* vp = device->state.viewport;
        if (!count || !rects) {
            U32 result = fillMemory(cpu, rt, {(S32)vp[0], (S32)vp[1], (S32)(vp[0] + vp[2]), (S32)(vp[1] + vp[3])}, pixel);
            if (result != DD_OK) {
                return result;
            }
        } else {
            for (U32 i = 0; i < count; i++) {
                U32 r = rects + 16 * i;
                U32 result = fillMemory(cpu, rt, {(S32)rd(cpu, r), (S32)rd(cpu, r + 4), (S32)rd(cpu, r + 8),
                                                  (S32)rd(cpu, r + 12)}, pixel);
                if (result != DD_OK) {
                    return result;
                }
            }
        }
    }
    Surface* z = attachedZ(rt);
    if ((flags & D3DCLEAR_ZBUFFER) && z) {
        z->depthClearPending = true;
        memcpy(&z->pendingDepth, &zBits, 4);
    }
    return DD_OK;
}

U32 clear(CPU* cpu, Device* device, U32 count, U32 rects, U32 flags, U32 colour, U32 zBits, U32 stencil) {
    U32 result = DDERR_GENERIC;
    if (!onGLThread([&] { result = clearOnGL(cpu, device, count, rects, flags, colour, zBits, stencil); })) {
        return clearInMemory(cpu, device, count, rects, flags, colour, zBits);
    }
    return result;
}

// Drawing ---------------------------------------------------------------------------------------

struct VertexLayout {
    U32 stride = 0;
    bool rhw = false;
    S32 position = 0, normal = -1, diffuse = -1, specular = -1;
    S32 tex[2] = {-1, -1};
    S32 texSize[2] = {2, 2};
};

VertexLayout layoutOf(U32 fvf) {
    VertexLayout l;
    U32 offset = 0;
    switch (fvf & 0xe) {
    case 0x2:
        offset = 12;
        break;
    case 0x4:
        l.rhw = true;
        offset = 16;
        break;
    default:
        // XYZB1..XYZB5: the blend weights are skipped (vertex blending is not supported).
        offset = 12 + 4 * (((fvf & 0xe) - 4) / 2);
        break;
    }
    if (fvf & 0x10) {
        l.normal = offset;
        offset += 12;
    }
    if (fvf & 0x20) {
        offset += 4;
    }
    if (fvf & 0x40) {
        l.diffuse = offset;
        offset += 4;
    }
    if (fvf & 0x80) {
        l.specular = offset;
        offset += 4;
    }
    U32 textures = (fvf >> 8) & 0xf;
    for (U32 i = 0; i < textures; i++) {
        static const S32 floats[4] = {2, 3, 4, 1};
        S32 size = floats[(fvf >> (16 + 2 * i)) & 3];
        if (i < 2) {
            l.tex[i] = offset;
            l.texSize[i] = size;
        }
        offset += 4 * size;
    }
    l.stride = offset;
    return l;
}

inline float asFloat(U32 bits) {
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

void colourOf(U32 c, float* out) {
    out[0] = ((c >> 16) & 0xff) / 255.0f;
    out[1] = ((c >> 8) & 0xff) / 255.0f;
    out[2] = (c & 0xff) / 255.0f;
    out[3] = ((c >> 24) & 0xff) / 255.0f;
}

GLenum compareFunc(U32 cmp) {
    return cmp >= 1 && cmp <= 8 ? GL_NEVER + (cmp - 1) : GL_ALWAYS;
}

GLenum blendFactor(U32 b) {
    switch (b) {
    case 1: return GL_ZERO;
    case 2: return GL_ONE;
    case 3: return GL_SRC_COLOR;
    case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA;
    case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR;
    case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    default: return GL_ONE;
    }
}

GLint wrapMode(U32 address) {
    switch (address) {
    case 2: return GL_MIRRORED_REPEAT;
    case 3:
    case 4: return GL_CLAMP_TO_EDGE;  // TODO: border colour
    default: return GL_REPEAT;
    }
}

GLint minFilterOf(U32 min, U32 mip, bool hasMips) {
    bool linear = min >= 2;
    if (!hasMips || mip <= 1) {
        return linear ? GL_LINEAR : GL_NEAREST;
    }
    if (mip == 2) {
        return linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    }
    return linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
}

// Binds the texture of a stage to its texture unit; the dummy texture when there is none.
Surface* bindStage(CPU* cpu, Device* device, U32 stage, bool keyed) {
    State& s = state();
    cActiveTexture(stage);
    Surface* texture = lookup<Surface>(device->state.textures[stage]);
    if (!texture || topLevel(texture) == device->target || texture->isZ()) {
        cBindTexture(s.dummyTexture);
        return nullptr;
    }
    Surface* top = topLevel(texture);
    cBindTexture(syncToGpu(cpu, top, keyed));
    const U32* tss = device->state.tss[stage];
    setSampler(top, wrapMode(tss[13]), wrapMode(tss[14]), minFilterOf(tss[17], tss[18], top->levels > 1),
               tss[16] >= 2 ? GL_LINEAR : GL_NEAREST);
    return top;
}

// A texture argument of a stage without a texture makes Wine use the current colour instead.
bool invalidOp(U32 op, U32 arg1, U32 arg2) {
    if (op == 1) {
        return false;
    }
    if ((arg1 & 0xf) == 2 && op != 3) {
        return true;
    }
    if ((arg2 & 0xf) == 2 && op != 2) {
        return true;
    }
    return false;
}

void transformVector(const float* m, const float* v, float* out, bool point) {
    for (int j = 0; j < 3; j++) {
        out[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + (point ? m[12 + j] : 0.0f);
    }
}

// The enabled lights in view space, as the shader and ProcessVertices use them.
struct ViewLights {
    int count = 0;
    GLint type[8] = {};
    float diffuse[32] = {}, specular[32] = {}, ambient[32] = {}, atten[32] = {};
    float position[24] = {}, direction[24] = {}, spot[24] = {};
};

void collectLights(const DeviceState& st, ViewLights& out) {
    const float* view = st.transforms[2];
    out = ViewLights();
    for (const auto& entry : st.lights) {
        const Light& light = entry.second;
        if (!light.set || !light.enabled) {
            continue;
        }
        if (out.count == 8) {
            break;
        }
        int c = out.count;
        float d[26];
        memcpy(d, light.data, sizeof(d));
        out.type[c] = (GLint)light.data[0];
        memcpy(&out.diffuse[c * 4], &d[1], 16);
        memcpy(&out.specular[c * 4], &d[5], 16);
        memcpy(&out.ambient[c * 4], &d[9], 16);
        transformVector(view, &d[13], &out.position[c * 3], true);
        float dir[3];
        transformVector(view, &d[16], dir, false);
        float length = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        for (int j = 0; j < 3; j++) {
            out.direction[c * 3 + j] = length > 0 ? dir[j] / length : 0.0f;
        }
        float a0 = d[21], a1 = d[22], a2 = d[23];
        if (a0 == 0 && a1 == 0 && a2 == 0) {
            a0 = 1;
        }
        out.atten[c * 4] = d[19] > 0 ? d[19] : 3.0e38f;
        out.atten[c * 4 + 1] = a0;
        out.atten[c * 4 + 2] = a1;
        out.atten[c * 4 + 3] = a2;
        out.spot[c * 3] = cosf(d[24] / 2);
        out.spot[c * 3 + 1] = cosf(d[25] / 2);
        out.spot[c * 3 + 2] = d[20];
        out.count++;
    }
}

void applyLights(const DeviceState& st) {
    ViewLights l;
    collectLights(st, l);
    u1i(loc.u_lightCount, l.count);
    u1iv(loc.u_lightType, 8, l.type);
    u4fv(loc.u_lightDiffuse, 8, l.diffuse);
    u4fv(loc.u_lightSpecular, 8, l.specular);
    u4fv(loc.u_lightAmbient, 8, l.ambient);
    u3fv(loc.u_lightPosition, 8, l.position);
    u3fv(loc.u_lightDirection, 8, l.direction);
    u4fv(loc.u_lightAtten, 8, l.atten);
    u3fv(loc.u_lightSpot, 8, l.spot);
}

// The inverse of the upper 3x3 of a row-major matrix, row-major. Singular matrices stay as
// they are, as in Wine.
void inverse3(const float* m, float* out) {
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (fabsf(det) < 1e-20f) {
        float copy[9] = {a, b, c, d, e, f, g, h, i};
        memcpy(out, copy, sizeof(copy));
        return;
    }
    float r = 1.0f / det;
    out[0] = (e * i - f * h) * r;
    out[1] = (c * h - b * i) * r;
    out[2] = (b * f - c * e) * r;
    out[3] = (f * g - d * i) * r;
    out[4] = (a * i - c * g) * r;
    out[5] = (c * d - a * f) * r;
    out[6] = (d * h - e * g) * r;
    out[7] = (b * g - a * h) * r;
    out[8] = (a * e - b * d) * r;
}

void multiply(float* out, const float* a, const float* b);

// Puts the device state into GL state and the uniforms of the fixed-function shader.
void applyState(CPU* cpu, Device* device, const VertexLayout& layout, U32 fvf) {
    State& s = state();
    const DeviceState& st = device->state;
    const U32* rs = st.rs;
    Surface* rt = device->target;
    bool full = device->changed || s.appliedDevice != device || s.appliedFvf != fvf;
    if (full) {
        cUseProgram(s.program);
        float vpW = (float)std::max<U32>(st.viewport[2], 1), vpH = (float)std::max<U32>(st.viewport[3], 1);
        if (layout.rhw) {
            cViewport(0, 0, rt->width, rt->height);
            cDepthRange(0.0f, 1.0f);
        } else {
            cViewport(st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3]);
            cDepthRange(asFloat(st.viewport[4]), asFloat(st.viewport[5]));
        }
        u1i(loc.u_rhw, layout.rhw ? 1 : 0);
        u2f(loc.u_rtSize, (float)rt->width, (float)rt->height);
        u2f(loc.u_vpSize, vpW, vpH);
        u1i(loc.u_hasDiffuse, layout.diffuse >= 0 ? 1 : 0);
        u1i(loc.u_hasSpecular, layout.specular >= 0 ? 1 : 0);
        bool lighting = rs[137] && !layout.rhw;
        u1i(loc.u_lighting, lighting ? 1 : 0);
        if (!layout.rhw) {
            float wv[16], wvp[16];
            multiply(wv, st.transforms[1], st.transforms[2]);
            multiply(wvp, wv, st.transforms[3]);
            um4(loc.u_wv, wv);
            um4(loc.u_wvp, wvp);
            // GLSL multiplies column vectors: inverse(WV) there is the row-vector n * transpose(inverse(WV)).
            float inv[9], columns[9];
            inverse3(wv, inv);
            for (int r = 0; r < 3; r++) {
                for (int c = 0; c < 3; c++) {
                    columns[c * 3 + r] = inv[r * 3 + c];
                }
            }
            um3(loc.u_normalMatrix, columns);
            u1i(loc.u_normalize, rs[143] ? 1 : 0);
        }
        if (lighting) {
            float material[17];
            memcpy(material, st.material, sizeof(material));
            u4fv(loc.u_matDiffuse, 1, &material[0]);
            u4fv(loc.u_matAmbient, 1, &material[4]);
            u4fv(loc.u_matSpecular, 1, &material[8]);
            u4fv(loc.u_matEmissive, 1, &material[12]);
            u1f(loc.u_matPower, material[16]);
            bool vertexColour = rs[141] != 0;
            u4i(loc.u_matSource, vertexColour ? rs[145] : 0, vertexColour ? rs[147] : 0,
                        vertexColour ? rs[146] : 0, vertexColour ? rs[148] : 0);
            float ambient[4];
            colourOf(rs[139], ambient);
            u4fv(loc.u_ambient, 1, ambient);
            u1i(loc.u_specularLight, rs[29] ? 1 : 0);
            u1i(loc.u_localViewer, rs[142] ? 1 : 0);
            applyLights(st);
        }
        int fogMode = 0;
        if (rs[28]) {
            if (rs[35]) {
                fogMode = (int)rs[35] + 1;
            } else if (layout.rhw || !rs[140]) {
                fogMode = 1;
            } else {
                fogMode = (int)rs[140] + 1;
            }
        }
        float fogStart = asFloat(rs[36]), fogEnd = asFloat(rs[37]);
        if (fogEnd == fogStart) {
            fogEnd = fogStart + 0.0001f;
        }
        u1i(loc.u_fogMode, fogMode);
        u3f(loc.u_fogParams, fogStart, fogEnd, asFloat(rs[38]));
        u1i(loc.u_rangeFog, rs[48] ? 1 : 0);
        u1i(loc.u_fog, fogMode ? 1 : 0);
        float colour[4];
        colourOf(rs[34], colour);
        u3fv(loc.u_fogColor, 1, colour);
        colourOf(rs[60], colour);
        u4fv(loc.u_tfactor, 1, colour);
        u1i(loc.u_specularAdd, rs[29] ? 1 : 0);
        u1i(loc.u_alphaFunc, rs[15] ? (GLint)rs[25] : 8);
        u1f(loc.u_alphaRef, (rs[24] & 0xff) / 255.0f);

        bool depth = rt->boundDepth != 0;
        if (rs[7] && depth) {
            cEnable(GL_DEPTH_TEST, true);
            cDepthFunc(compareFunc(rs[23]));
        } else {
            cEnable(GL_DEPTH_TEST, false);
        }
        cDepthMask(rs[14] && depth ? GL_TRUE : GL_FALSE);
        if (rs[27]) {
            cEnable(GL_BLEND, true);
            if (rs[19] == 12) {
                cBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else if (rs[19] == 13) {
                cBlendFunc(GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA);
            } else {
                cBlendFunc(blendFactor(rs[19]), blendFactor(rs[20]));
            }
        } else {
            cEnable(GL_BLEND, false);
        }
        if (rs[22] == 2) {
            cEnable(GL_CULL_FACE, true);
            cCullFace(GL_FRONT);
        } else if (rs[22] == 3) {
            cEnable(GL_CULL_FACE, true);
            cCullFace(GL_BACK);
        } else {
            cEnable(GL_CULL_FACE, false);
        }
        if (rs[47]) {
            cEnable(GL_POLYGON_OFFSET_FILL, true);
            cPolygonOffset(0.0f, -2.0f * (float)rs[47]);
        } else {
            cEnable(GL_POLYGON_OFFSET_FILL, false);
        }
        cEnable(GL_SCISSOR_TEST, false);
        cColorMask(true, true, true, rt->format.a != 0);
        if (rs[52]) {
            notImplemented(M_IDirect3DDevice7_SetRenderState, DD_OK);  // TODO: stencil
        }
        s.appliedDevice = device;
        s.appliedFvf = fvf;
        device->changed = false;
    }

    // Texture stages: every draw, as texture contents change without a state change.
    Surface* textures[2] = {bindStage(cpu, device, 0, rs[41] != 0), bindStage(cpu, device, 1, false)};
    GLint colour[8] = {}, alpha[8] = {};
    bool enabled = true;
    for (U32 i = 0; i < 2; i++) {
        const U32* tss = st.tss[i];
        U32 cop = enabled ? tss[1] : 1, ca1 = tss[2], ca2 = tss[3];
        U32 aop = tss[4], aa1 = tss[5], aa2 = tss[6];
        if (cop == 1) {
            enabled = false;
        } else if (!textures[i]) {
            if (invalidOp(cop, ca1, ca2)) {
                cop = 2;
                ca1 = 1;
            }
            if (invalidOp(aop, aa1, aa2)) {
                aop = 2;
                aa1 = 1;
            }
        }
        colour[i * 4] = (GLint)cop;
        colour[i * 4 + 1] = (GLint)ca1;
        colour[i * 4 + 2] = (GLint)ca2;
        colour[i * 4 + 3] = (GLint)(tss[11] & 7);
        alpha[i * 4] = (GLint)aop;
        alpha[i * 4 + 1] = (GLint)aa1;
        alpha[i * 4 + 2] = (GLint)aa2;
    }
    u4iv(loc.u_color, 2, colour);
    u4iv(loc.u_alpha, 2, alpha);
    u1i(loc.u_colorKey, rs[41] && textures[0] && textures[0]->hasSrcKey ? 1 : 0);
}

GLenum primitiveMode(U32 type) {
    switch (type) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_STRIP;
    case 4: return GL_TRIANGLES;
    case 5: return GL_TRIANGLE_STRIP;
    case 6: return GL_TRIANGLE_FAN;
    default: return 0xffffffff;
    }
}

void vertexAttribute(GLuint index, S32 offset, GLint size, GLenum type, GLboolean normalized, U32 stride, U32 base,
                     float x, float y, float z, float w) {
    long long& enabled = glCache.attribEnabled[index];
    if (offset < 0) {
        if (enabled != 0) {
            enabled = 0;
            glDisableVertexAttribArray(index);
        }
        float* v = glCache.attribValue[index];
        if (!glCache.attribValueKnown[index] || v[0] != x || v[1] != y || v[2] != z || v[3] != w) {
            v[0] = x;
            v[1] = y;
            v[2] = z;
            v[3] = w;
            glCache.attribValueKnown[index] = true;
            glVertexAttrib4f(index, x, y, z, w);
        }
        return;
    }
    if (enabled != 1) {
        enabled = 1;
        glEnableVertexAttribArray(index);
    }
    GLCache::Pointer& p = glCache.pointers[index];
    uintptr_t address = base + offset;
    GLuint buffer = (GLuint)glCache.arrayBuffer;
    if (!p.known || p.buffer != buffer || p.size != size || p.type != type || p.normalized != normalized ||
        p.stride != (GLsizei)stride || p.offset != address) {
        p = {true, buffer, size, type, normalized, (GLsizei)stride, address};
        glVertexAttribPointer(index, size, type, normalized, stride, (void*)address);
    }
}

// DrawPrimitive and its relatives: vertices from guest memory or a vertex buffer, 16-bit indices.
U32 drawPrimitiveOnGL(CPU* cpu, Device* device, U32 type, U32 fvf, U32 vertices, U32 vertexCount, U32 indices,
                  U32 indexCount, VertexBuffer* vb, U32 startVertex) {
    State& s = state();
    GLenum mode = primitiveMode(type);
    if (mode == 0xffffffff) {
        return DDERR_INVALIDPARAMS;
    }
    if (!vertexCount || (indices && !indexCount)) {
        return DD_OK;
    }
    if (!ensureGL(cpu, device->ddraw) || !ensurePrograms()) {
        return DDERR_GENERIC;
    }
    if (!bindTarget(cpu, device->target)) {
        return DDERR_GENERIC;
    }
    VertexLayout layout = layoutOf(fvf);
    U32 base = 0;
    if (vb) {
        if (!vb->memory) {
            return DD_OK;
        }
        if (!vb->buffer) {
            glGenBuffers(1, &vb->buffer);
            vb->dirty = true;
        }
        cBindArray(vb->buffer);
        if (vb->dirty) {
            s.staging.resize(vb->size);
            cpu->memory->memcpy(s.staging.data(), vb->memory, vb->size);
            glBufferData(GL_ARRAY_BUFFER, vb->size, s.staging.data(), GL_DYNAMIC_DRAW);
            vb->dirty = false;
        }
        base = startVertex * layout.stride;
    } else {
        U32 bytes = vertexCount * layout.stride;
        s.staging.resize(bytes);
        cpu->memory->memcpy(s.staging.data(), vertices, bytes);
        cBindArray(s.streamVertices);
        glBufferData(GL_ARRAY_BUFFER, bytes, s.staging.data(), GL_STREAM_DRAW);
    }
    applyState(cpu, device, layout, fvf);
    U32 stride = layout.stride;
    vertexAttribute(0, layout.position, layout.rhw ? 4 : 3, GL_FLOAT, GL_FALSE, stride, base, 0, 0, 0, 1);
    vertexAttribute(1, layout.normal, 3, GL_FLOAT, GL_FALSE, stride, base, 0, 0, 0, 0);
    vertexAttribute(2, layout.diffuse, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, base, 1, 1, 1, 1);
    vertexAttribute(3, layout.specular, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, base, 0, 0, 0, 1);
    vertexAttribute(4, layout.tex[0], layout.texSize[0], GL_FLOAT, GL_FALSE, stride, base, 0, 0, 0, 1);
    vertexAttribute(5, layout.tex[1], layout.texSize[1], GL_FLOAT, GL_FALSE, stride, base, 0, 0, 0, 1);
    if (indices) {
        s.staging.resize(indexCount * 2);
        cpu->memory->memcpy(s.staging.data(), indices, indexCount * 2);
        cBindElement(s.streamIndices);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * 2, s.staging.data(), GL_STREAM_DRAW);
        glDrawElements(mode, indexCount, GL_UNSIGNED_SHORT, nullptr);
    } else {
        glDrawArrays(mode, 0, vertexCount);
    }
    device->target->gpuDirty = true;
    s.statsDraws++;
    if (device->draws++ == 0) {
        klog_fmt("d3d7: first draw, FVF %x, %d vertices, GL error %x", fvf, vertexCount, glGetError());
    }
    return DD_OK;
}

U32 drawPrimitive(CPU* cpu, Device* device, U32 type, U32 fvf, U32 vertices, U32 vertexCount, U32 indices,
                  U32 indexCount, VertexBuffer* vb, U32 startVertex) {
    U32 result = DDERR_GENERIC;
    bool drawn = onGLThread([&] { result = drawPrimitiveOnGL(cpu, device, type, fvf, vertices, vertexCount, indices, indexCount, vb, startVertex); });
    if (!drawn) {
        if (state().skippedDraws++ < 10) {
            klog("d3d7: a draw on another thread was skipped while the GL thread was busy");
        }
        return DD_OK;
    }
    return result;
}

// ProcessVertices ---------------------------------------------------------------------------------

float clamp01(float v) {
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

U32 packColour(const float* c) {
    U32 r = (U32)(clamp01(c[0]) * 255 + 0.5f), g = (U32)(clamp01(c[1]) * 255 + 0.5f);
    U32 b = (U32)(clamp01(c[2]) * 255 + 0.5f), a = (U32)(clamp01(c[3]) * 255 + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

void unpackColour(U32 c, float* out) {
    colourOf(c, out);
}

// A material colour from its source: the material, the vertex diffuse (1) or specular (2) colour.
void materialColour(U32 source, const float* material, const U8* vertex, const VertexLayout& l, float* out) {
    if (source == 1 && l.diffuse >= 0) {
        U32 c;
        memcpy(&c, vertex + l.diffuse, 4);
        unpackColour(c, out);
    } else if (source == 2 && l.specular >= 0) {
        U32 c;
        memcpy(&c, vertex + l.specular, 4);
        unpackColour(c, out);
    } else {
        memcpy(out, material, 16);
    }
}

// Transforms, lights and fogs vertices of one buffer into another on the CPU, as Wine's
// process_vertices_strided does for ddraw (clipping is not done there either). Positions behind
// the camera are written projected all the same: the shader rebuilds clip coordinates from the
// reciprocal w, so GL clips such triangles correctly.
U32 processVertices(CPU* cpu, VertexBuffer* dst, U32 op, U32 dstIndex, U32 count, VertexBuffer* src, U32 srcIndex,
                    Device* device) {
    State& s = state();
    if (!(op & 1) || !src || !device) {
        return DDERR_INVALIDPARAMS;
    }
    if (srcIndex + count > src->count || dstIndex + count > dst->count) {
        return DDERR_INVALIDPARAMS;
    }
    if (!count) {
        return DD_OK;
    }
    if (!dst->memory || !src->memory) {
        U32 need = (dst->memory ? 0 : dst->size) + (src->memory ? 0 : src->size);
        if (!haveRoom(need + 32)) {
            return needMemory(cpu, need + 32);
        }
        for (VertexBuffer* vb : {dst, src}) {
            if (!vb->memory) {
                vb->memory = guestAlloc(vb->size);
                cpu->memory->memset(vb->memory, 0, vb->size);
            }
        }
    }
    const DeviceState& st = device->state;
    const U32* rs = st.rs;
    VertexLayout sl = layoutOf(src->fvf), dl = layoutOf(dst->fvf);
    float wv[16], wvp[16], inv[9];
    multiply(wv, st.transforms[1], st.transforms[2]);
    multiply(wvp, wv, st.transforms[3]);
    inverse3(wv, inv);
    bool lighting = rs[137] && (op & 0x400) && (dl.diffuse >= 0 || dl.specular >= 0);
    ViewLights lights;
    if (lighting) {
        collectLights(st, lights);
    }
    float material[17];
    memcpy(material, st.material, sizeof(material));
    static const float black[4] = {0, 0, 0, 0};
    bool specularOn = rs[29] != 0;
    const float* materialSpecular = specularOn ? &material[8] : black;
    float power = specularOn ? material[16] : 0.0f;
    U32 diffuseSource = 1, specularSource = 2, ambientSource = 0, emissiveSource = 0;
    if (lighting) {
        if (rs[141]) {
            diffuseSource = rs[145];
            specularSource = rs[146];
            ambientSource = rs[147];
            emissiveSource = rs[148];
        } else {
            diffuseSource = specularSource = 0;
        }
    }
    float ambientLight[4];
    colourOf(rs[139], ambientLight);
    U32 fogMode = rs[140];
    float fogStart = asFloat(rs[36]), fogEnd = asFloat(rs[37]), density = asFloat(rs[38]);
    if (fogEnd == fogStart) {
        fogEnd = fogStart + 0.0001f;
    }
    bool normalize = rs[143] != 0, localViewer = rs[142] != 0, rangeFog = rs[48] != 0;
    float vx = (float)st.viewport[0], vy = (float)st.viewport[1];
    float vw = (float)st.viewport[2], vh = (float)st.viewport[3];
    float minZ = asFloat(st.viewport[4]), maxZ = asFloat(st.viewport[5]);

    std::vector<U8> in(count * sl.stride), out(count * dl.stride);
    cpu->memory->memcpy(in.data(), src->memory + srcIndex * sl.stride, (U32)in.size());
    cpu->memory->memcpy(out.data(), dst->memory + dstIndex * dl.stride, (U32)out.size());
    for (U32 v = 0; v < count; v++) {
        const U8* vertex = &in[v * sl.stride];
        U8* target = &out[v * dl.stride];
        float p[3];
        memcpy(p, vertex + sl.position, 12);
        float clip[4];
        for (int j = 0; j < 4; j++) {
            clip[j] = p[0] * wvp[j] + p[1] * wvp[4 + j] + p[2] * wvp[8 + j] + wvp[12 + j];
        }
        float w = clip[3];
        if (fabsf(w) < 1e-20f) {
            w = w < 0 ? -1e-20f : 1e-20f;
        }
        float screen[4] = {(clip[0] / w) * vw / 2 + vw / 2 + vx, -(clip[1] / w) * vh / 2 + vh / 2 + vy,
                           (clip[2] / w) * (maxZ - minZ) + minZ, 1.0f / w};
        memcpy(target + dl.position, screen, dl.rhw ? 16 : 12);
        if (dl.normal >= 0 && sl.normal >= 0) {
            memcpy(target + dl.normal, vertex + sl.normal, 12);
        }
        float eye[3];
        transformVector(wv, p, eye, true);
        float ambient[4] = {ambientLight[0], ambientLight[1], ambientLight[2], 0};
        float diffuse[4] = {}, specular[4] = {};
        if (lighting) {
            float n[3] = {};
            bool hasNormal = sl.normal >= 0;
            if (hasNormal) {
                float raw[3];
                memcpy(raw, vertex + sl.normal, 12);
                // n * transpose(inverse(WV))
                for (int j = 0; j < 3; j++) {
                    n[j] = raw[0] * inv[j * 3] + raw[1] * inv[j * 3 + 1] + raw[2] * inv[j * 3 + 2];
                }
                if (normalize) {
                    float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (len > 0) {
                        n[0] /= len;
                        n[1] /= len;
                        n[2] /= len;
                    }
                }
            }
            float eyeLen = sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
            float eyeDir[3] = {eyeLen > 0 ? eye[0] / eyeLen : 0, eyeLen > 0 ? eye[1] / eyeLen : 0,
                               eyeLen > 0 ? eye[2] / eyeLen : 0};
            for (int i = 0; i < lights.count; i++) {
                float l[3], att = 1.0f;
                if (lights.type[i] == 3) {
                    for (int j = 0; j < 3; j++) {
                        l[j] = -lights.direction[i * 3 + j];
                    }
                } else {
                    float d[3];
                    for (int j = 0; j < 3; j++) {
                        d[j] = lights.position[i * 3 + j] - eye[j];
                    }
                    float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                    if (!(dist <= lights.atten[i * 4])) {
                        continue;
                    }
                    for (int j = 0; j < 3; j++) {
                        l[j] = dist > 0 ? d[j] / dist : 0;
                    }
                    float a = lights.atten[i * 4 + 1] + lights.atten[i * 4 + 2] * dist + lights.atten[i * 4 + 3] * dist * dist;
                    att = a > 0 ? 1.0f / a : 0.0f;
                    if (lights.type[i] == 2) {
                        const float* sd = &lights.direction[i * 3];
                        float rho = -(l[0] * sd[0] + l[1] * sd[1] + l[2] * sd[2]);
                        float cosTheta = lights.spot[i * 3], cosPhi = lights.spot[i * 3 + 1];
                        if (rho <= cosPhi) {
                            att = 0;
                        } else if (rho < cosTheta) {
                            att *= powf((rho - cosPhi) / std::max(cosTheta - cosPhi, 1e-6f), lights.spot[i * 3 + 2]);
                        }
                    }
                }
                for (int j = 0; j < 3; j++) {
                    ambient[j] += lights.ambient[i * 4 + j] * att;
                }
                if (!hasNormal) {
                    continue;
                }
                float nl = l[0] * n[0] + l[1] * n[1] + l[2] * n[2];
                float c = clamp01(nl);
                for (int j = 0; j < 3; j++) {
                    diffuse[j] += lights.diffuse[i * 4 + j] * c * att;
                }
                float h[3];
                for (int j = 0; j < 3; j++) {
                    h[j] = l[j] - (localViewer ? eyeDir[j] : (j == 2 ? 1.0f : 0.0f));
                }
                float hl = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
                if (hl > 0) {
                    float t = (n[0] * h[0] + n[1] * h[1] + n[2] * h[2]) / hl;
                    if (t > 0 && nl > 0) {
                        float f = att * powf(t, power);
                        for (int j = 0; j < 3; j++) {
                            specular[j] += lights.specular[i * 4 + j] * f;
                        }
                    }
                }
            }
        }
        if (dl.diffuse >= 0) {
            float md[4], colour[4];
            materialColour(diffuseSource, &material[0], vertex, sl, md);
            if (lighting) {
                float ma[4], me[4];
                materialColour(ambientSource, &material[4], vertex, sl, ma);
                materialColour(emissiveSource, &material[12], vertex, sl, me);
                for (int j = 0; j < 3; j++) {
                    colour[j] = ambient[j] * ma[j] + diffuse[j] * md[j] + me[j];
                }
                colour[3] = md[3];
            } else {
                memcpy(colour, md, 16);
            }
            U32 packed = packColour(colour);
            memcpy(target + dl.diffuse, &packed, 4);
        }
        if (dl.specular >= 0) {
            float ms[4], colour[4];
            materialColour(specularSource, materialSpecular, vertex, sl, ms);
            if (lighting) {
                for (int j = 0; j < 3; j++) {
                    colour[j] = specular[j] * ms[j];
                }
                colour[3] = ms[3];
            } else {
                memcpy(colour, ms, 16);
            }
            if (fogMode) {
                float coord = rangeFog ? sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]) : fabsf(eye[2]);
                float f = fogMode == 3 ? (fogEnd - coord) / (fogEnd - fogStart)
                          : fogMode == 1 ? expf(-coord * density)
                                         : expf(-coord * coord * density * density);
                colour[3] = f;
            }
            U32 packed = packColour(colour);
            memcpy(target + dl.specular, &packed, 4);
        }
        U32 textures = (dst->fvf >> 8) & 0xf;
        U32 srcOffset = 0, dstOffset = 0;
        // Texture coordinates follow the colours: copy each set at the destination's size.
        {
            S32 srcTex = sl.tex[0] >= 0 ? sl.tex[0] : (S32)sl.stride;
            S32 dstTex = dl.tex[0] >= 0 ? dl.tex[0] : (S32)dl.stride;
            U32 srcCount = (src->fvf >> 8) & 0xf;
            srcOffset = srcTex;
            dstOffset = dstTex;
            static const U32 floats[4] = {2, 3, 4, 1};
            for (U32 t = 0; t < textures; t++) {
                U32 size = floats[(dst->fvf >> (16 + 2 * t)) & 3];
                if (t < srcCount) {
                    U32 srcSize = floats[(src->fvf >> (16 + 2 * t)) & 3];
                    memcpy(target + dstOffset, vertex + srcOffset, 4 * std::min(size, srcSize));
                    srcOffset += 4 * srcSize;
                }
                dstOffset += 4 * size;
            }
        }
    }
    cpu->memory->memcpy(dst->memory + dstIndex * dl.stride, out.data(), (U32)out.size());
    dst->dirty = true;
    return DD_OK;
}

U32 deviceCall(CPU* cpu, U32 id) {
    Device* device = lookup<Device>(ARG(1));
    if (!device) {
        return DDERR_INVALIDOBJECT;
    }
    DeviceState& st = device->state;
    if (id != M_IDirect3DDevice7_DrawPrimitive && id != M_IDirect3DDevice7_DrawIndexedPrimitive &&
        id != M_IDirect3DDevice7_DrawPrimitiveVB && id != M_IDirect3DDevice7_DrawIndexedPrimitiveVB) {
        device->changed = true;
    }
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
            data[18] = 1.0f;                     // direction (0, 0, 1)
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
        if (ARG(3) == 12) {
            // D3DTSS_ADDRESS sets ADDRESSU and ADDRESSV.
            target(device).tss[ARG(2)][13] = target(device).tss[ARG(2)][14] = ARG(4);
            if (StateMask* m = recordMask(device)) {
                m->tss[ARG(2) * 32 + 13] = m->tss[ARG(2) * 32 + 14] = true;
            }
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
        return drawPrimitive(cpu, device, ARG(2), ARG(3), ARG(4), ARG(5), 0, 0, nullptr, 0);
    case M_IDirect3DDevice7_DrawIndexedPrimitive:
        return drawPrimitive(cpu, device, ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), nullptr, 0);
    case M_IDirect3DDevice7_DrawPrimitiveVB:
    case M_IDirect3DDevice7_DrawIndexedPrimitiveVB: {
        VertexBuffer* vb = lookup<VertexBuffer>(ARG(3));
        if (!vb) {
            return DDERR_INVALIDPARAMS;
        }
        bool indexed = id == M_IDirect3DDevice7_DrawIndexedPrimitiveVB;
        return drawPrimitive(cpu, device, ARG(2), vb->fvf, 0, ARG(5), indexed ? ARG(6) : 0, indexed ? ARG(7) : 0, vb,
                             ARG(4));
    }
    case M_IDirect3DDevice7_DrawPrimitiveStrided:
    case M_IDirect3DDevice7_DrawIndexedPrimitiveStrided:
        // TODO: strided vertices; the game does not use them.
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

// Diagnostic: the methods threads other than the GL thread call, each logged the first time and
// again at its 1000th, 10000th, ... call.
void noteOtherThread(CPU* cpu, U32 id) {
    State& s = state();
    if (!s.glThread || cpu->thread->id == s.glThread) {
        return;
    }
    static std::unordered_map<U32, U32> counts;
    U32 n = ++counts[id];
    if (n == 1 || n == 1000 || n == 10000 || n == 100000) {
        const MethodName* m = methodName(id);
        klog_fmt("d3d7: thread %d (GL thread %d) calls %s::%s, %d times so far", cpu->thread->id, s.glThread,
                 m ? m->iface : "?", m ? m->method : "?", n);
    }
}

bool d3d7IsGLThread() {
    return onGLThreadNow;
}

bool d3d7HasWaitingWork() {
    return waitingGLJobs.load() > 0;
}

bool d3d7RunWaitingWork() {
    State& s = state();
    std::unique_lock<std::recursive_mutex> lock(s.mutex, std::try_to_lock);
    if (!lock.owns_lock() || s.glJobs.empty()) {
        return false;
    }
    s.glEntries++;
    runGLJobs();
    return true;
}

void d3d7Call(CPU* cpu, U32 index) {
    std::unique_lock<std::recursive_mutex> lock(state().mutex);
    std::unique_lock<std::recursive_mutex>* outer = callLock;
    callLock = &lock;
    if (onGLThreadNow) {
        state().glEntries++;
        runGLJobs();
    }
    noteOtherThread(cpu, index & 0xffff);
    EAX = call(cpu, index & 0xffff);
    state().statsCalls++;
    callLock = outer;
}

#endif
