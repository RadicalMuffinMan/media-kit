// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef SURFACE_THREAD_H_
#define SURFACE_THREAD_H_

#include "surface_output.h"

// The fallback for when mpv's EGL context can't be made without a config, so
// can't draw into the surface: a thread of its own, with its own context and
// mpv render context. mpv takes one render context per core, so the texture's
// has to be gone first, and `vo` off until |started| says this one is up.
typedef struct _SurfaceThread SurfaceThread;

// |started| comes on the main thread with whether mpv's render context was
// created, and after it |framed|, once mpv's first frame is on the surface (or
// at once while the surface is hidden). The thread runs until
// |surface_thread_stop| either way.
SurfaceThread* surface_thread_start(SurfaceOutput* surface,
                                    mpv_handle* handle,
                                    SurfaceOutputResultCallback started,
                                    SurfaceOutputResultCallback framed,
                                    gpointer data);

// Unbinds the surface and frees mpv's render context. `vo` must be off it, or
// freeing waits on the core.
void surface_thread_stop(SurfaceThread* self);

#endif  // SURFACE_THREAD_H_
