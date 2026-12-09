// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef SURFACE_OUTPUT_H_
#define SURFACE_OUTPUT_H_

#include <flutter_linux/flutter_linux.h>
#include <mpv/client.h>

// A Wayland subsurface below the Flutter view for mpv to draw into, tagged for
// HDR when the output takes it. It owns no thread or GL context: whichever
// thread renders binds a context to it (texture_gl.cc when mpv's context can
// draw anywhere, surface_thread.cc otherwise).
//
// EGL objects are passed untyped, so this header goes with epoxy's EGL header
// and the system one alike.
typedef struct _SurfaceOutput SurfaceOutput;

// Main thread. Whether a switch to or from the surface happened.
typedef void (*SurfaceOutputResultCallback)(gboolean ok, gpointer context);

// Main thread. What the surface settled on against the compositor's preferred
// description: HDR at |peak| nits, or SDR.
typedef void (*SurfaceOutputChangedCallback)(gboolean hdr,
                                             guint32 peak,
                                             gpointer user_data);

// --- Main thread --------------------------------------------------------------

// NULL when the display isn't Wayland or the compositor lacks subsurfaces.
SurfaceOutput* surface_output_new(FlView* view);

// What the compositor offers, without making a surface: |supported| when a
// surface can be made, |hdr| when it can also be tagged PQ/BT.2020. FALSE when
// it can't tell yet, because the window isn't realised.
gboolean surface_output_probe(FlView* view,
                              gboolean* supported,
                              gboolean* hdr);

// Destroys the surface. Whatever renders into it must have unbound it.
void surface_output_free(SurfaceOutput* self);

void surface_output_set_listener(SurfaceOutput* self,
                                 SurfaceOutputChangedCallback changed,
                                 gpointer user_data);

// How to wake the thread rendering into the surface when the geometry or
// visibility changes.
void surface_output_set_wake(SurfaceOutput* self,
                             void (*wake)(gpointer),
                             gpointer data);

// The mpv core the surface sets options on. It does so through a client of
// its own, so the replies never reach the app's handle; freed with the
// surface, which has to happen before the core is destroyed.
void surface_output_set_mpv(SurfaceOutput* self, mpv_handle* core);

// mpv's options as they were before the surface changes them (target-*,
// dither-depth), put back by |surface_output_restore_options|. NULL values
// mean "auto".
void surface_output_set_restore(SurfaceOutput* self,
                                const gchar* const* keys,
                                const gchar* const* values,
                                guint count);

// In physical pixels, relative to the Flutter view.
void surface_output_set_geometry(SurfaceOutput* self,
                                 gint x,
                                 gint y,
                                 gint width,
                                 gint height);

void surface_output_set_visible(SurfaceOutput* self, gboolean visible);

// Sets mpv's target-* options again, after the app overwrote them. Whatever the
// app set the restored options to is what goes back when the surface goes.
void surface_output_retarget(SurfaceOutput* self);

// --- The rendering thread -------------------------------------------------------

// A GL ES context for |display| (an EGLDisplay) made with the surface's window
// config, for a thread whose own context can't be made current on it. NULL on
// failure.
gpointer surface_output_create_context(gpointer display);

// Makes |context| (an EGLContext) current on the surface and tags the surface
// for the output. The context has to be made without a config
// (EGL_KHR_no_config_context) or by |surface_output_create_context|.
gboolean surface_output_bind(SurfaceOutput* self,
                             gpointer display,
                             gpointer context);

// Every wakeup while bound: takes what the main thread changed and the
// compositor's events. TRUE when a frame is to be drawn now into framebuffer 0,
// at |width| x |height|.
gboolean surface_output_prepare(SurfaceOutput* self,
                                gboolean new_frame,
                                gint* width,
                                gint* height);

// After drawing.
gboolean surface_output_swap(SurfaceOutput* self);

// While still bound: puts mpv's options back for frames about to go to the
// texture. Asynchronous, like every mpv call the surface makes.
void surface_output_restore_options(SurfaceOutput* self);

// Takes the surface off the screen and leaves |context| current without it.
void surface_output_unbind(SurfaceOutput* self, gpointer context);

#endif  // SURFACE_OUTPUT_H_
