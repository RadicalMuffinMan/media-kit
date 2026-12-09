// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/video_output_manager.h"

#include "include/media_kit_video/surface_switch.h"

// What it takes to build a core's texture output again, after the surface's
// fallback had to free it.
typedef struct {
  VideoOutputConfiguration configuration;
  TextureUpdateCallback texture_update_callback;
  gpointer texture_update_callback_context;
  gint64 width;
  gint64 height;
} TextureRecipe;

struct _VideoOutputManager {
  GObject parent_instance;
  GHashTable* video_outputs;
  FlTextureRegistrar* texture_registrar;
  FlView* view;
  GHashTable* recipes;  /* handle -> TextureRecipe* */
  GHashTable* switches; /* handle -> SurfaceSwitch*, once a surface is asked */
  SurfaceOutputListener surface_listener;
  gpointer surface_listener_context;
  // What the compositor offers, asked once it can answer.
  gboolean probed;
  gboolean surface_supported;
  gboolean surface_hdr;
};

G_DEFINE_TYPE(VideoOutputManager, video_output_manager, G_TYPE_OBJECT)

static void video_output_manager_init(VideoOutputManager* self) {
  self->video_outputs = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                              nullptr, g_object_unref);
  self->recipes =
      g_hash_table_new_full(g_direct_hash, g_direct_equal, nullptr, g_free);
  self->switches = g_hash_table_new(g_direct_hash, g_direct_equal);
  self->surface_listener = NULL;
  self->surface_listener_context = NULL;
}

static void video_output_manager_dispose(GObject* object) {
  VideoOutputManager* self = VIDEO_OUTPUT_MANAGER(object);
  g_hash_table_unref(self->video_outputs);
  g_hash_table_unref(self->recipes);
  g_hash_table_unref(self->switches);
  G_OBJECT_CLASS(video_output_manager_parent_class)->dispose(object);
}

static void video_output_manager_class_init(VideoOutputManagerClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = video_output_manager_dispose;
}

VideoOutputManager* video_output_manager_new(
    FlTextureRegistrar* texture_registrar,
    FlView* view) {
  VideoOutputManager* video_output_manager = VIDEO_OUTPUT_MANAGER(
      g_object_new(video_output_manager_get_type(), nullptr));
  video_output_manager->texture_registrar = texture_registrar;
  video_output_manager->view = view;
  return video_output_manager;
}

static void video_output_manager_build_texture(gint64 handle, gpointer data);

void video_output_manager_create(VideoOutputManager* self,
                                 gint64 handle,
                                 VideoOutputConfiguration configuration,
                                 TextureUpdateCallback texture_update_callback,
                                 gpointer texture_update_callback_context) {
  TextureRecipe* recipe = g_new0(TextureRecipe, 1);
  recipe->configuration = configuration;
  recipe->texture_update_callback = texture_update_callback;
  recipe->texture_update_callback_context = texture_update_callback_context;
  g_hash_table_replace(self->recipes, GINT_TO_POINTER(handle), recipe);
  SurfaceSwitch* surface = (SurfaceSwitch*)g_hash_table_lookup(
      self->switches, GINT_TO_POINTER(handle));
  // The surface's fallback has mpv's only render context: the texture is
  // built when it lets go.
  if (surface != NULL && surface_switch_holds_core(surface)) {
    return;
  }
  if (!g_hash_table_contains(self->video_outputs, GINT_TO_POINTER(handle))) {
    video_output_manager_build_texture(handle, self);
  }
}

void video_output_manager_set_size(VideoOutputManager* self,
                                   gint64 handle,
                                   gint64 width,
                                   gint64 height) {
  TextureRecipe* recipe =
      (TextureRecipe*)g_hash_table_lookup(self->recipes, GINT_TO_POINTER(handle));
  if (recipe != NULL) {
    recipe->width = width;
    recipe->height = height;
  }
  if (g_hash_table_contains(self->video_outputs, GINT_TO_POINTER(handle))) {
    VideoOutput* video_output = VIDEO_OUTPUT(
        g_hash_table_lookup(self->video_outputs, GINT_TO_POINTER(handle)));
    video_output_set_size(video_output, width, height);
  }
}

void video_output_manager_dispose(VideoOutputManager* self, gint64 handle) {
  SurfaceSwitch* surface = (SurfaceSwitch*)g_hash_table_lookup(
      self->switches, GINT_TO_POINTER(handle));
  if (surface != NULL) {
    // Before the core is destroyed: a render context on it goes first.
    g_hash_table_remove(self->switches, GINT_TO_POINTER(handle));
    surface_switch_free(surface);
  }
  g_hash_table_remove(self->recipes, GINT_TO_POINTER(handle));
  if (g_hash_table_contains(self->video_outputs, GINT_TO_POINTER(handle))) {
    g_hash_table_remove(self->video_outputs, GINT_TO_POINTER(handle));
  }
}

// --- Surface output ---------------------------------------------------------------

// SurfaceSwitchHost: the texture side of a core, as the switch needs it.

static VideoOutput* video_output_manager_texture(gint64 handle, gpointer data) {
  VideoOutputManager* self = VIDEO_OUTPUT_MANAGER(data);
  return (VideoOutput*)g_hash_table_lookup(self->video_outputs,
                                           GINT_TO_POINTER(handle));
}

// Stops the render thread and frees mpv's render context before returning:
// a main loop callback still holding a reference would otherwise put off the
// dispose, while the caller frees the surface or makes a new render context.
static void video_output_manager_drop_texture(gint64 handle, gpointer data) {
  VideoOutputManager* self = VIDEO_OUTPUT_MANAGER(data);
  GObject* video_output = (GObject*)g_hash_table_lookup(
      self->video_outputs, GINT_TO_POINTER(handle));
  if (video_output == NULL) {
    return;
  }
  g_object_run_dispose(video_output);
  g_hash_table_remove(self->video_outputs, GINT_TO_POINTER(handle));
}

static void video_output_manager_build_texture(gint64 handle, gpointer data) {
  VideoOutputManager* self = VIDEO_OUTPUT_MANAGER(data);
  TextureRecipe* recipe =
      (TextureRecipe*)g_hash_table_lookup(self->recipes, GINT_TO_POINTER(handle));
  if (recipe == NULL) {
    return;
  }
  g_autoptr(VideoOutput) video_output = video_output_new(
      self->texture_registrar, self->view, handle, recipe->configuration);
  video_output_set_texture_update_callback(
      video_output, recipe->texture_update_callback,
      recipe->texture_update_callback_context);
  if (recipe->width > 0 && recipe->height > 0) {
    video_output_set_size(video_output, recipe->width, recipe->height);
  }
  g_hash_table_insert(self->video_outputs, GINT_TO_POINTER(handle),
                      g_object_ref(video_output));
}

static void video_output_manager_surface_changed(gint64 handle,
                                                 gboolean hdr,
                                                 guint32 peak,
                                                 gpointer data) {
  VideoOutputManager* self = VIDEO_OUTPUT_MANAGER(data);
  if (self->surface_listener != NULL) {
    self->surface_listener(handle, hdr, peak, self->surface_listener_context);
  }
}

// The core's switch, made on first use. NULL for a core with no output.
static SurfaceSwitch* video_output_manager_switch(VideoOutputManager* self,
                                                  gint64 handle) {
  if (!g_hash_table_contains(self->recipes, GINT_TO_POINTER(handle))) {
    return NULL;
  }
  SurfaceSwitch* surface = (SurfaceSwitch*)g_hash_table_lookup(
      self->switches, GINT_TO_POINTER(handle));
  if (surface == NULL) {
    SurfaceSwitchHost host = {
        video_output_manager_texture,
        video_output_manager_drop_texture,
        video_output_manager_build_texture,
        video_output_manager_surface_changed,
        self,
    };
    surface = surface_switch_new(self->view, handle, host);
    g_hash_table_insert(self->switches, GINT_TO_POINTER(handle), surface);
  }
  return surface;
}

void video_output_manager_set_surface_listener(VideoOutputManager* self,
                                               SurfaceOutputListener listener,
                                               gpointer context) {
  self->surface_listener = listener;
  self->surface_listener_context = context;
}

void video_output_manager_set_surface_output(VideoOutputManager* self,
                                             gint64 handle,
                                             gboolean on,
                                             SurfaceOutputResultCallback result,
                                             gpointer context) {
  SurfaceSwitch* surface = video_output_manager_switch(self, handle);
  if (surface == NULL) {
    result(FALSE, context);
    return;
  }
  surface_switch_set(surface, on, result, context);
}

void video_output_manager_set_surface_geometry(VideoOutputManager* self,
                                               gint64 handle,
                                               gint x,
                                               gint y,
                                               gint width,
                                               gint height) {
  SurfaceSwitch* surface = video_output_manager_switch(self, handle);
  if (surface != NULL) {
    surface_switch_set_geometry(surface, x, y, width, height);
  }
}

void video_output_manager_set_surface_visible(VideoOutputManager* self,
                                              gint64 handle,
                                              gboolean visible) {
  SurfaceSwitch* surface = video_output_manager_switch(self, handle);
  if (surface != NULL) {
    surface_switch_set_visible(surface, visible);
  }
}

void video_output_manager_retarget_surface(VideoOutputManager* self,
                                           gint64 handle) {
  SurfaceSwitch* surface = video_output_manager_switch(self, handle);
  if (surface != NULL) {
    surface_switch_retarget(surface);
  }
}

// The compositor's globals don't change while the app runs.
static void video_output_manager_probe(VideoOutputManager* self) {
  if (!self->probed) {
    self->probed = surface_output_probe(self->view, &self->surface_supported,
                                        &self->surface_hdr);
  }
}

gboolean video_output_manager_surface_supported(VideoOutputManager* self) {
  video_output_manager_probe(self);
  return self->surface_supported;
}

gboolean video_output_manager_surface_hdr_supported(VideoOutputManager* self) {
  video_output_manager_probe(self);
  return self->surface_hdr;
}
