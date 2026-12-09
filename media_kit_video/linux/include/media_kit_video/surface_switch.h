// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef SURFACE_SWITCH_H_
#define SURFACE_SWITCH_H_

#include "surface_output.h"
#include "video_output.h"

// Moves one mpv core's video between Flutter's texture and a surface output.
// mpv's context was made without a config, so the texture's render thread
// draws into the surface as well, and switching only changes where the next
// frame goes.
typedef struct _SurfaceSwitch SurfaceSwitch;

// What the switch needs from whoever holds the core's texture output.
typedef struct {
  // The core's texture output, NULL while there is none.
  VideoOutput* (*texture)(gint64 handle, gpointer data);
  // The surface settled on HDR (at |peak| nits) or SDR.
  void (*changed)(gint64 handle, gboolean hdr, guint32 peak, gpointer data);
  gpointer data;
} SurfaceSwitchHost;

SurfaceSwitch* surface_switch_new(FlView* view,
                                  gint64 handle,
                                  SurfaceSwitchHost host);

// Frees the switch and its surface. The texture's render thread may be
// drawing into it: the caller stops it first.
void surface_switch_free(SurfaceSwitch* self);

// To the surface, or back to the texture. |result| comes on the main thread:
// FALSE when the surface could not be set up, and the texture stays. While a
// switch is under way another one is refused, except a switch off, which
// cancels a switch on still waiting for its frame.
void surface_switch_set(SurfaceSwitch* self,
                        gboolean on,
                        SurfaceOutputResultCallback result,
                        gpointer context);

// Kept from before a surface exists, so the first frame needn't wait for it.
void surface_switch_set_geometry(SurfaceSwitch* self,
                                 gint x,
                                 gint y,
                                 gint width,
                                 gint height);

void surface_switch_set_visible(SurfaceSwitch* self, gboolean visible);

void surface_switch_retarget(SurfaceSwitch* self);

#endif  // SURFACE_SWITCH_H_
