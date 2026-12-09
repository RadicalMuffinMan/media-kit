// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/surface_switch.h"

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
  gboolean leaving;

  // The switch waiting for an answer from the render thread, and which way.
  SurfaceOutputResultCallback pending;
  gpointer pending_context;
  gboolean pending_on;
  // Counts switches: an answer meant for one that was cancelled is dropped.
  guint generation;
  // Answers come through the main loop: they find out the switch is gone.
  std::shared_ptr<bool> alive;

  // Where the surface goes, kept from before it exists. Shown unless the app
  // hid it; nothing is drawn until it has a geometry.
  gboolean has_geometry;
  gint x, y, width, height;
  gboolean visible;
};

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
  }
  surface_output_set_visible(surface, self->visible);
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
struct SwitchRef {
  SurfaceSwitch* self;
  std::shared_ptr<bool> alive;
  guint generation;
};

static SwitchRef* surface_switch_ref(SurfaceSwitch* self) {
  return new SwitchRef{self, self->alive, self->generation};
}

// From the texture's render thread, which draws into the surface. Dropped when
// the switch is gone or the answer is for a switch cancelled since.
static void on_switched(gboolean ok, gpointer data) {
  auto* ref = static_cast<SwitchRef*>(data);
  SurfaceSwitch* self = *ref->alive && ref->generation == ref->self->generation
                            ? ref->self
                            : NULL;
  delete ref;
  if (self == NULL || self->surface == NULL) {
    return;
  }
  const gboolean leaving = self->leaving;
  if (leaving || !ok) {
    surface_output_free(self->surface);
    self->surface = NULL;
    self->leaving = FALSE;
    surface_switch_set_underlay(self, FALSE);
  }
  surface_switch_answer(self, leaving ? TRUE : ok);
}

static gboolean surface_switch_enter(SurfaceSwitch* self,
                                     VideoOutput* texture) {
  self->surface = surface_switch_new_surface(self);
  if (self->surface == NULL) {
    return FALSE;
  }
  self->leaving = FALSE;
  surface_switch_set_underlay(self, TRUE);
  video_output_set_surface(texture, self->surface, on_switched,
                           surface_switch_ref(self));
  return TRUE;
}

static void surface_switch_leave(SurfaceSwitch* self) {
  VideoOutput* texture = self->host.texture(self->handle, self->host.data);
  self->leaving = TRUE;
  video_output_set_surface(texture, NULL, on_switched,
                           surface_switch_ref(self));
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
  self->visible = TRUE;
  return self;
}

void surface_switch_free(SurfaceSwitch* self) {
  *self->alive = false;
  if (self->surface != NULL) {
    surface_output_free(self->surface);
    surface_switch_set_underlay(self, FALSE);
  }
  surface_switch_answer(self, FALSE);
  delete self;
}

void surface_switch_set(SurfaceSwitch* self,
                        gboolean on,
                        SurfaceOutputResultCallback result,
                        gpointer context) {
  if (self->pending != NULL) {
    if (on || !self->pending_on) {
      result(FALSE, context);
      return;
    }
    // Off goes ahead of a switch on still waiting for its frame. That one
    // hears it failed.
    self->generation++;
    surface_switch_answer(self, FALSE);
  }
  if (on == (self->surface != NULL)) {
    result(TRUE, context);
    return;
  }
  self->generation++;
  self->pending_on = on;
  self->pending = result;
  self->pending_context = context;
  if (!on) {
    // Answered once the texture has a frame.
    surface_switch_leave(self);
    return;
  }
  // Answered once the surface has a frame. Only for an app that asked for it
  // when creating the output, and where mpv's context could be made without a
  // config.
  VideoOutput* texture = self->host.texture(self->handle, self->host.data);
  if (texture == NULL || !video_output_wants_surface(texture) ||
      !video_output_supports_shared_surface(texture) ||
      !surface_switch_enter(self, texture)) {
    surface_switch_answer(self, FALSE);
  }
}

void surface_switch_set_geometry(SurfaceSwitch* self,
                                 gint x,
                                 gint y,
                                 gint width,
                                 gint height) {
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
