/*
 *  Copyright (C) 2026  The BoxedWine Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef __D3D7_H__
#define __D3D7_H__

// A native DirectDraw 7 / Direct3D 7 for 32-bit Windows programs: the guest's ddraw.dll is a set
// of int 0x99 stubs numbered from D3D7_INDEX_BASE (d3d7_methods.h), handled here with WebGL 2.

#if defined(__EMSCRIPTEN__) && defined(BOXEDWINE_OPENGL)
#define BOXEDWINE_D3D7 1

inline bool d3d7IsIndex(U32 index) {
    return (index & 0xFFFF0000u) == 0xD3D70000u;
}

void d3d7Call(CPU* cpu, U32 index);

// Other threads' GL work is run by the thread that owns the layer's WebGL context, also while it
// is blocked in the kernel (the game's main thread waits for its loader thread, which draws): the
// layer wakes its condition and BoxedWineCondition::wait runs the work through these.
// True on the host thread that owns the context.
bool d3d7IsGLThread();
// Whether other threads handed the GL thread work, read without a lock.
bool d3d7HasWaitingWork();
// Runs other threads' GL work if there is any; true if it ran some. Call without kernel locks held.
bool d3d7RunWaitingWork();
#endif

#endif
