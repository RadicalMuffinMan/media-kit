// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/surface_switch.h"

#include "include/media_kit_video/surface_thread.h"

#include <memory>

// What mpv's options the surface changes, so leaving it puts them back.
static const gchar* const kSurfaceKeys[] = {"target-trc", "target-prim",
                                            "target-peak", "dither-depth"};
#define SURFACE_KEY_COUNT G_N_ELEMENTS(kSurfaceKeys)

struct _SurfaceSwitch {
  FlView* view;
  gint64 handle;
  SurfaceSwitchHost host;

  SurfaceOutput* surface;
  // How the surface is drawn into: by the texture's render thread (shared),
  // or by a thread of its own (fallback).
  gboolean shared;
  SurfaceThread* thread;
  gboolean leaving;

  // The switch waiting for an answer from a render thread.
  SurfaceOutputResultCallback pending;
  gpointer pending_context;
  // Answers come through the main loop: they find out the switch is gone.
  std::shared_ptr<bool> alive;

  // Fallback only: `vo` and the subtitle track, put back after `vo` moves.
  gchar* vo;
  gchar* sid;

  // Where the surface goes, kept from before it exists.
  gboolean has_geometry;
  gint x, y, width, height;
  gboolean visible;
};

// --- Shared by both ways --------------------------------------------------------

static void surface_switch_set_underlay(SurfaceSwitch* self, gboolean on) {
  GdkRGBA color = {0, 0, 0, on ? 0.0 : 1.0};
  fl_view_set_background_color(self->view, &color);
  gtk_widget_queue_draw(GTK_WIDGET(self->view));
}

static void on_surface_changed(gboolean hdr, guint32 peak, gpointer data) {
  auto* self = static_cast<SurfaceSwitch*>(data);
  if (self->host.changed != NULL) {
    self->host.changed(self->handle, hdr, peak, self->host.data);
  }
}

// A surface already where the app put it, that knows mpv's options as they
// are now, to put them back later.
static SurfaceOutput* surface_switch_new_surface(SurfaceSwitch* self) {
  SurfaceOutput* surface = surface_output_new(self->view);
  if (surface == NULL) {
    return NULL;
  }
  mpv_handle* mpv = (mpv_handle*)self->handle;
  surface_output_set_mpv(surface, mpv);
  gchar* values[SURFACE_KEY_COUNT];
  for (guint i = 0; i < SURFACE_KEY_COUNT; i++) {
    values[i] = mpv_get_property_string(mpv, kSurfaceKeys[i]);
  }
  surface_output_set_restore(surface, kSurfaceKeys, values, SURFACE_KEY_COUNT);
  for (guint i = 0; i < SURFACE_KEY_COUNT; i++) {
    mpv_free(values[i]);
  }
  surface_output_set_listener(surface, on_surface_changed, self);
  if (self->has_geometry) {
    surface_output_set_geometry(surface, self->x, self->y, self->width,
                                self->height);
    surface_output_set_visible(surface, self->visible);
  }
  return surface;
}

static void surface_switch_answer(SurfaceSwitch* self, gboolean ok) {
  SurfaceOutputResultCallback pending = self->pending;
  gpointer context = self->pending_context;
  self->pending = NULL;
  self->pending_context = NULL;
  if (pending != NULL) {
    pending(ok, context);
  }
}

// Carries the switch through the main loop, unless it is freed meanwhile.
typedef struct {
  SurfaceSwitch* self;
  std::shared_ptr<bool> alive;
} SwitchRef;

static SwitchRef* surface_switch_ref(SurfaceSwitch* self) {
  return new SwitchRef{self, self->alive};
}

// --- Shared: the texture's render thread draws into the surface ------------------

static void on_shared_switched(gboolean ok, gpointer data) {
  auto* ref = static_cast<SwitchRef*>(data);
  SurfaceSwitch* self = *ref->alive ? ref->self : NULL;
  delete ref;
  if (self == NULL || self->surface == NULL) {
    return;
  }
  const gboolean leaving = self->leaving;
  if (leaving || !ok) {
    surface_output_free(self->surface);
    self->surface = NULL;
    self->shared = FALSE;
    self->leaving = FALSE;
    surface_switch_set_underlay(self, FALSE);
  }
  surface_switch_answer(self, leaving ? TRUE : ok);
}

static gboolean surface_switch_enter_shared(SurfaceSwitch* self,
                                            VideoOutput* texture) {
  self->surface = surface_switch_new_surface(self);
  if (self->surface == NULL) {
    return FALSE;
  }
  self->shared = TRUE;
  self->leaving = FALSE;
  surface_switch_set_underlay(self, TRUE);
  video_output_set_surface(texture, self->surface, on_shared_switched,
                           surface_switch_ref(self));
  return TRUE;
}

static void surface_switch_leave_shared(SurfaceSwitch* self) {
  VideoOutput* texture = self->host.texture(self->handle, self->host.data);
  self->leaving = TRUE;
  video_output_set_surface(texture, NULL, on_shared_switched,
                           surface_switch_ref(self));
}

// --- Fallback: a thread of the surface's own takes mpv's render context ----------

// Puts `vo` back as it was, which brings mpv up on whichever render context is
// there now. Swapping `vo` drops the subtitle track, so it is selected again.
static void surface_switch_resume_vo(SurfaceSwitch* self) {
  mpv_handle* mpv = (mpv_handle*)self->handle;
  mpv_set_property_string(mpv, "vo", self->vo != NULL ? self->vo : "libmpv");
  if (self->sid != NULL) {
    mpv_set_property_string(mpv, "sid", self->sid);
  }
  g_clear_pointer(&self->vo, mpv_free);
  g_clear_pointer(&self->sid, mpv_free);
}

// Back to the texture. The thread puts mpv's options back as it stops.
static void surface_switch_drop_thread(SurfaceSwitch* self) {
  mpv_set_property_string((mpv_handle*)self->handle, "vo", "null");
  surface_thread_stop(self->thread);
  self->thread = NULL;
  surface_output_free(self->surface);
  self->surface = NULL;
  surface_switch_set_underlay(self, FALSE);
  self->host.build_texture(self->handle, self->host.data);
}

static void on_thread_started(gboolean ok, gpointer data) {
  auto* ref = static_cast<SwitchRef*>(data);
  SurfaceSwitch* self = *ref->alive ? ref->self : NULL;
  delete ref;
  if (self == NULL || self->thread == NULL) {
    return;
  }
  if (!ok) {
    g_printerr("media_kit: SurfaceOutput: falling back to the texture.\n");
    surface_switch_drop_thread(self);
  }
  surface_switch_resume_vo(self);
  surface_switch_answer(self, ok);
}

static gboolean surface_switch_enter_thread(SurfaceSwitch* self) {
  self->surface = surface_switch_new_surface(self);
  if (self->surface == NULL) {
    return FALSE;
  }
  mpv_handle* mpv = (mpv_handle*)self->handle;
  self->vo = mpv_get_property_string(mpv, "vo");
  self->sid = mpv_get_property_string(mpv, "sid");
  // mpv takes one render context per core: the texture's goes first, with
  // `vo` off so nothing renders in between.
  mpv_set_property_string(mpv, "vo", "null");
  self->host.drop_texture(self->handle, self->host.data);
  surface_switch_set_underlay(self, TRUE);
  self->thread = surface_thread_start(self->surface, mpv, on_thread_started,
                                      surface_switch_ref(self));
  return TRUE;
}

static void surface_switch_leave_thread(SurfaceSwitch* self) {
  mpv_handle* mpv = (mpv_handle*)self->handle;
  self->vo = mpv_get_property_string(mpv, "vo");
  self->sid = mpv_get_property_string(mpv, "sid");
  surface_switch_drop_thread(self);
  surface_switch_resume_vo(self);
}

// --- API --------------------------------------------------------------------------

SurfaceSwitch* surface_switch_new(FlView* view,
                                  gint64 handle,
                                  SurfaceSwitchHost host) {
  auto* self = new SurfaceSwitch();
  self->view = view;
  self->handle = handle;
  self->host = host;
  self->alive = std::make_shared<bool>(true);
  return self;
}

void surface_switch_free(SurfaceSwitch* self) {
  *self->alive = false;
  if (self->thread != NULL) {
    // Runs before the core is destroyed; its render context goes first.
    mpv_set_property_string((mpv_handle*)self->handle, "vo", "null");
    surface_thread_stop(self->thread);
  } else if (self->surface != NULL) {
    // The texture's render thread draws into the surface: it stops, and lets
    // go of the surface, with the texture output.
    self->host.drop_texture(self->handle, self->host.data);
  }
  if (self->surface != NULL) {
    surface_output_free(self->surface);
    surface_switch_set_underlay(self, FALSE);
  }
  surface_switch_answer(self, FALSE);
  g_clear_pointer(&self->vo, mpv_free);
  g_clear_pointer(&self->sid, mpv_free);
  delete self;
}

void surface_switch_set(SurfaceSwitch* self,
                        gboolean on,
                        SurfaceOutputResultCallback result,
                        gpointer context) {
  if (self->pending != NULL) {
    result(FALSE, context);
    return;
  }
  if (on == (self->surface != NULL)) {
    result(TRUE, context);
    return;
  }
  if (!on) {
    if (self->shared) {
      // Answered once the texture has a frame and the surface is gone.
      self->pending = result;
      self->pending_context = context;
      surface_switch_leave_shared(self);
    } else {
      surface_switch_leave_thread(self);
      result(TRUE, context);
    }
    return;
  }
  // Answered once the surface has a frame (shared) or mpv's render context is
  // up on it (fallback).
  self->pending = result;
  self->pending_context = context;
  VideoOutput* texture = self->host.texture(self->handle, self->host.data);
  // Only for an app that asked for it when creating the output.
  if (texture == NULL || !video_output_wants_surface(texture)) {
    surface_switch_answer(self, FALSE);
    return;
  }
  const gboolean started = video_output_supports_shared_surface(texture)
                               ? surface_switch_enter_shared(self, texture)
                               : surface_switch_enter_thread(self);
  if (!started) {
    surface_switch_answer(self, FALSE);
  }
}

void surface_switch_set_geometry(SurfaceSwitch* self,
                                 gint x,
                                 gint y,
                                 gint width,
                                 gint height) {
  if (!self->has_geometry) {
    self->visible = TRUE;
  }
  self->has_geometry = TRUE;
  self->x = x;
  self->y = y;
  self->width = width;
  self->height = height;
  if (self->surface != NULL) {
    surface_output_set_geometry(self->surface, x, y, width, height);
  }
}

void surface_switch_set_visible(SurfaceSwitch* self, gboolean visible) {
  self->visible = visible;
  if (self->surface != NULL) {
    surface_output_set_visible(self->surface, visible);
  }
}

void surface_switch_retarget(SurfaceSwitch* self) {
  if (self->surface != NULL) {
    surface_output_retarget(self->surface);
  }
}

gboolean surface_switch_holds_core(SurfaceSwitch* self) {
  return self->thread != NULL;
}
