// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

// The surface output: a Wayland subsurface placed below the Flutter view, which
// is made transparent over it. Unlike a Flutter texture, the subsurface can
// carry HDR: it is tagged PQ/BT.2020 through color-management-v1 when the
// output asks for HDR, and mpv renders for that output's peak.

#include "include/media_kit_video/surface_output.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gdk/gdkwayland.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "color-management-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

namespace {

// Who to tell, from the main thread. Cleared when the output is freed, so a
// notice still in the main loop drops itself.
struct Owner {
  bool alive = true;
  SurfaceOutputChangedCallback changed = nullptr;
  gpointer user_data = nullptr;
};

// What the output takes, from the window's preferred image description.
struct Output {
  bool hdr = false;
  // In 0.0001 cd/m², as the protocol counts minimum luminance.
  uint32_t min = 0;
  uint32_t peak = 0;

  bool operator==(const Output& other) const {
    return hdr == other.hdr && min == other.min && peak == other.peak;
  }
  bool operator!=(const Output& other) const { return !(*this == other); }
};

// The parts of the preferred description that decide the output.
struct Preferred {
  bool has_tf = false;
  uint32_t tf = 0;
  bool has_luminances = false;
  uint32_t max = 0;
  uint32_t reference = 0;
  bool has_target = false;
  uint32_t target_min = 0;
  uint32_t target_max = 0;

  // HDR when the output wants an HDR transfer function, or when its target
  // goes well above SDR white: a compositor in HDR mode can prefer gamma 2.2
  // with an extended range instead of PQ.
  Output ToOutput() const {
    const uint32_t ref = has_luminances ? reference : 203;
    const uint32_t peak = has_target ? target_max : (has_luminances ? max : 0);
    const bool hdr_tf =
        has_tf && (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ ||
                   tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG);
    if (!hdr_tf && peak <= ref * 3 / 2) return Output{};
    Output output;
    output.hdr = true;
    output.min = has_target ? target_min : 50;
    output.peak = peak > ref ? peak : 1000;
    return output;
  }
};

struct VideoSurface {
  GtkWidget* window = nullptr;
  GtkWidget* view = nullptr;

  wl_display* display = nullptr;
  // A queue of our own, so GDK never dispatches (or swallows) these events.
  wl_event_queue* queue = nullptr;
  wl_display* display_wrapper = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_subcompositor* subcompositor = nullptr;
  wp_viewporter* viewporter = nullptr;
  wp_color_manager_v1* manager = nullptr;
  wp_fractional_scale_manager_v1* fractional_manager = nullptr;

  wl_surface* parent = nullptr;
  wl_surface* surface = nullptr;
  wl_subsurface* subsurface = nullptr;
  wp_viewport* viewport = nullptr;
  wp_fractional_scale_v1* fractional = nullptr;
  wp_color_management_surface_v1* color_surface = nullptr;
  wp_color_management_surface_feedback_v1* feedback = nullptr;

  // What the compositor offers.
  bool parametric = false;
  bool mastering = false;
  bool perceptual = false;
  bool pq = false;
  bool bt2020 = false;

  // Filled by queue dispatch, only ever on the thread doing the dispatching.
  int description_state = 0;  // 0 pending, 1 ready, -1 failed
  Preferred preferred;
  bool info_done = false;
  bool preferred_changed = false;
  // The compositor's exact scale for the surface, in 120ths; 0 until it says.
  uint32_t preferred_scale = 0;

  // Main thread only. The geometry the app gave, in physical pixels relative
  // to the view, kept to place the subsurface again when the view moves in
  // the window (decorations going away on fullscreen).
  int position_x = INT32_MIN;
  int position_y = INT32_MIN;
  bool has_geometry = false;
  int geometry_x = 0;
  int geometry_y = 0;
  gulong allocate_handler = 0;
  // Lets notices posted to the main loop find out the output is gone.
  std::shared_ptr<Owner> owner;
  // Wakes whichever thread renders into the surface when something changed.
  void (*wake_hook)(gpointer) = nullptr;
  gpointer wake_data = nullptr;
  // Set on the main thread, taken by the rendering thread, under |mutex|.
  std::mutex mutex;
  // mpv's options as they were before the surface changed them, or as the app
  // set them since; put back when the surface goes.
  std::vector<std::pair<std::string, std::string>> restore;
  // What the surface itself last set each option to.
  std::map<std::string, std::string> own;
  int buffer_width = 0;
  int buffer_height = 0;
  int logical_width = 0;
  int logical_height = 0;
  int scale = 1;
  bool visible = false;
  // Set when mpv's target-* options may have been overwritten (a custom
  // mpv.conf applied over them), so they are set again.
  bool retarget = false;

  // Set on the main thread before the first bind, freed with the surface.
  mpv_handle* mpv = nullptr;
  mpv_handle* client = nullptr;

  // The rendering thread only, while bound.
  EGLDisplay target_display = EGL_NO_DISPLAY;
  EGLSurface target_surface = EGL_NO_SURFACE;
  wl_egl_window* target_window = nullptr;
  int target_width = 1;
  int target_height = 1;
  int dest_width = 0;
  int dest_height = 0;
  int dest_scale = 0;
  bool target_mapped = false;
  bool target_dirty = true;
  bool have_output = false;
  Output preferred_output;
  Output applied_output;
};

// --- Wayland listeners -------------------------------------------------------

void OnGlobal(void* data, wl_registry* registry, uint32_t name,
              const char* interface, uint32_t version) {
  auto* s = static_cast<VideoSurface*>(data);
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    s->compositor = static_cast<wl_compositor*>(
        wl_registry_bind(registry, name, &wl_compositor_interface,
                         version < 4 ? version : 4));
  } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
    s->subcompositor = static_cast<wl_subcompositor*>(
        wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
  } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
    s->viewporter = static_cast<wp_viewporter*>(
        wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
  } else if (strcmp(interface, wp_color_manager_v1_interface.name) == 0) {
    s->manager = static_cast<wp_color_manager_v1*>(
        wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1));
  } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) ==
             0) {
    s->fractional_manager = static_cast<wp_fractional_scale_manager_v1*>(
        wl_registry_bind(registry, name,
                         &wp_fractional_scale_manager_v1_interface, 1));
  }
}

void OnGlobalRemove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {OnGlobal, OnGlobalRemove};

void OnPreferredScale(void* data, wp_fractional_scale_v1*, uint32_t scale) {
  static_cast<VideoSurface*>(data)->preferred_scale = scale;
}

const wp_fractional_scale_v1_listener kFractionalScaleListener = {
    OnPreferredScale,
};

void OnSupportedIntent(void* data, wp_color_manager_v1*, uint32_t intent) {
  if (intent == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) {
    static_cast<VideoSurface*>(data)->perceptual = true;
  }
}

void OnSupportedFeature(void* data, wp_color_manager_v1*, uint32_t feature) {
  auto* s = static_cast<VideoSurface*>(data);
  if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) s->parametric = true;
  if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES) {
    s->mastering = true;
  }
}

void OnSupportedTf(void* data, wp_color_manager_v1*, uint32_t tf) {
  if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) {
    static_cast<VideoSurface*>(data)->pq = true;
  }
}

void OnSupportedPrimaries(void* data, wp_color_manager_v1*,
                          uint32_t primaries) {
  if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020) {
    static_cast<VideoSurface*>(data)->bt2020 = true;
  }
}

void OnManagerDone(void*, wp_color_manager_v1*) {}

const wp_color_manager_v1_listener kManagerListener = {
    OnSupportedIntent, OnSupportedFeature, OnSupportedTf,
    OnSupportedPrimaries, OnManagerDone,
};

void OnPreferredChanged(void* data, wp_color_management_surface_feedback_v1*,
                        uint32_t) {
  static_cast<VideoSurface*>(data)->preferred_changed = true;
}

void OnPreferredChanged2(void* data,
                         wp_color_management_surface_feedback_v1* feedback,
                         uint32_t, uint32_t identity_lo) {
  OnPreferredChanged(data, feedback, identity_lo);
}

const wp_color_management_surface_feedback_v1_listener kFeedbackListener = {
    OnPreferredChanged,
    OnPreferredChanged2,
};

void OnDescriptionFailed(void* data, wp_image_description_v1*, uint32_t cause,
                         const char* message) {
  g_warning("media_kit: SurfaceOutput: image description failed (%u): %s", cause,
            message ? message : "");
  static_cast<VideoSurface*>(data)->description_state = -1;
}

void OnDescriptionReady(void* data, wp_image_description_v1*, uint32_t) {
  static_cast<VideoSurface*>(data)->description_state = 1;
}

void OnDescriptionReady2(void* data, wp_image_description_v1* description,
                         uint32_t, uint32_t identity_lo) {
  OnDescriptionReady(data, description, identity_lo);
}

const wp_image_description_v1_listener kDescriptionListener = {
    OnDescriptionFailed,
    OnDescriptionReady,
    OnDescriptionReady2,
};

void OnInfoDone(void* data, wp_image_description_info_v1*) {
  static_cast<VideoSurface*>(data)->info_done = true;
}
void OnInfoIcc(void*, wp_image_description_info_v1*, int32_t icc, uint32_t) {
  close(icc);
}
void OnInfoPrimaries(void*, wp_image_description_info_v1*, int32_t, int32_t,
                     int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {}
void OnInfoPrimariesNamed(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTfPower(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTfNamed(void* data, wp_image_description_info_v1*, uint32_t tf) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_tf = true;
  preferred.tf = tf;
}
void OnInfoLuminances(void* data, wp_image_description_info_v1*, uint32_t,
                      uint32_t max_lum, uint32_t reference_lum) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_luminances = true;
  preferred.max = max_lum;
  preferred.reference = reference_lum;
}
void OnInfoTargetPrimaries(void*, wp_image_description_info_v1*, int32_t,
                           int32_t, int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t) {}
void OnInfoTargetLuminance(void* data, wp_image_description_info_v1*,
                           uint32_t min_lum, uint32_t max_lum) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_target = true;
  preferred.target_min = min_lum;
  preferred.target_max = max_lum;
}
void OnInfoTargetMaxCll(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTargetMaxFall(void*, wp_image_description_info_v1*, uint32_t) {}

const wp_image_description_info_v1_listener kInfoListener = {
    OnInfoDone,         OnInfoIcc,          OnInfoPrimaries,
    OnInfoPrimariesNamed, OnInfoTfPower,    OnInfoTfNamed,
    OnInfoLuminances,   OnInfoTargetPrimaries, OnInfoTargetLuminance,
    OnInfoTargetMaxCll, OnInfoTargetMaxFall,
};

// --- Color management (render thread while it runs) -----------------------

bool Roundtrip(VideoSurface* s) {
  return wl_display_roundtrip_queue(s->display, s->queue) >= 0;
}

// Waits for the ready/failed event of the description just created.
bool WaitDescription(VideoSurface* s) {
  for (int i = 0; i < 10 && s->description_state == 0; i++) {
    if (!Roundtrip(s)) return false;
  }
  return s->description_state == 1;
}

// The output the window's preferred description asks for, or SDR when it
// cannot be read.
Output QueryOutput(VideoSurface* s) {
  if (s->feedback == nullptr) return Output{};
  s->description_state = 0;
  wp_image_description_v1* description =
      wp_color_management_surface_feedback_v1_get_preferred(s->feedback);
  wp_image_description_v1_add_listener(description, &kDescriptionListener, s);
  if (!WaitDescription(s)) {
    wp_image_description_v1_destroy(description);
    return Output{};
  }
  s->preferred = Preferred{};
  s->info_done = false;
  wp_image_description_info_v1* info =
      wp_image_description_v1_get_information(description);
  wp_image_description_info_v1_add_listener(info, &kInfoListener, s);
  for (int i = 0; i < 10 && !s->info_done; i++) {
    if (!Roundtrip(s)) break;
  }
  // The info object is destroyed by the compositor after `done`.
  wp_image_description_v1_destroy(description);
  return s->preferred.ToOutput();
}

// Properties are set asynchronously: the render thread must never wait on the
// mpv core (see mpv/render.h).
// Replies come back on the surface's own client and are dropped here.
void MpvSet(VideoSurface* s, const char* name, const std::string& value) {
  const char* data = value.c_str();
  if (s->client == nullptr) {
    if (s->mpv != nullptr) {
      mpv_set_property_async(s->mpv, 0, name, MPV_FORMAT_STRING, &data);
    }
    return;
  }
  mpv_set_property_async(s->client, 0, name, MPV_FORMAT_STRING, &data);
  while (mpv_wait_event(s->client, 0)->event_id != MPV_EVENT_NONE) {
  }
}

// An option the surface sets for itself, as opposed to one it puts back. A
// different value found there later was set by the app.
void SetOwn(VideoSurface* s, const char* name, const std::string& value) {
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    s->own[name] = value;
  }
  MpvSet(s, name, value);
}

bool TagPq(VideoSurface* s, const Output& output) {
  if (s->color_surface == nullptr) return false;
  wp_image_description_creator_params_v1* params =
      wp_color_manager_v1_create_parametric_creator(s->manager);
  wp_image_description_creator_params_v1_set_tf_named(
      params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
  wp_image_description_creator_params_v1_set_primaries_named(
      params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
  // mpv renders for this peak, so the compositor has nothing to tone map.
  // Without it the compositor reads the surface as reaching 10000 nits and
  // compresses everything below its own peak.
  if (s->mastering) {
    wp_image_description_creator_params_v1_set_mastering_luminance(
        params, output.min, output.peak);
    wp_image_description_creator_params_v1_set_max_cll(params, output.peak);
  }
  s->description_state = 0;
  wp_image_description_v1* description =
      wp_image_description_creator_params_v1_create(params);
  wp_image_description_v1_add_listener(description, &kDescriptionListener, s);
  if (!WaitDescription(s)) {
    wp_image_description_v1_destroy(description);
    return false;
  }
  wp_color_management_surface_v1_set_image_description(
      s->color_surface, description,
      WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
  wp_image_description_v1_destroy(description);

  SetOwn(s, "target-trc", "pq");
  SetOwn(s, "target-prim", "bt.2020");
  SetOwn(s, "target-peak", std::to_string(output.peak));
  return true;
}

void TagSdr(VideoSurface* s) {
  if (s->color_surface != nullptr) {
    wp_color_management_surface_v1_unset_image_description(s->color_surface);
  }
  SetOwn(s, "target-trc", "auto");
  SetOwn(s, "target-prim", "auto");
  SetOwn(s, "target-peak", "auto");
}

// --- Main-thread notifications --------------------------------------------

struct OutputNotice {
  std::shared_ptr<Owner> owner;
  bool hdr;
  uint32_t peak;
};

void PostOutput(VideoSurface* s, bool hdr, uint32_t peak) {
  g_idle_add(
      [](gpointer data) -> gboolean {
        auto* notice = static_cast<OutputNotice*>(data);
        if (notice->owner->alive && notice->owner->changed != nullptr) {
          notice->owner->changed(notice->hdr, notice->peak,
                                 notice->owner->user_data);
        }
        delete notice;
        return G_SOURCE_REMOVE;
      },
      new OutputNotice{s->owner, hdr, peak});
}

// --- EGL --------------------------------------------------------------------

// 10 bits per channel when the driver offers it, 8 otherwise, for a GL ES
// context to draw into a window surface.
EGLConfig ChooseConfig(EGLDisplay display, int* depth,
                       EGLint renderable = EGL_OPENGL_ES2_BIT) {
  for (int bits : {10, 8}) {
    const EGLint attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, renderable,
        EGL_RED_SIZE,     bits,           EGL_GREEN_SIZE,      bits,
        EGL_BLUE_SIZE,    bits,           EGL_ALPHA_SIZE,      0,
        EGL_NONE,
    };
    EGLConfig configs[64];
    EGLint count = 0;
    if (!eglChooseConfig(display, attribs, configs, 64, &count)) continue;
    for (EGLint i = 0; i < count; i++) {
      EGLint red = 0;
      eglGetConfigAttrib(display, configs[i], EGL_RED_SIZE, &red);
      if (red == bits) {
        *depth = bits;
        return configs[i];
      }
    }
  }
  return nullptr;
}

// --- Surface lifetime (main thread) ---------------------------------------

// The compositor's globals, bound on a queue of our own, and what its colour
// manager offers. |gdk_window| is the realised toplevel on a Wayland display.
VideoSurface* Connect(FlView* view, GtkWidget* window, GdkWindow* gdk_window) {
  GdkDisplay* gdk_display = gtk_widget_get_display(window);
  auto* s = new VideoSurface();
  s->window = window;
  s->view = GTK_WIDGET(view);
  s->display = gdk_wayland_display_get_wl_display(gdk_display);
  s->parent = gdk_wayland_window_get_wl_surface(gdk_window);

  s->queue = wl_display_create_queue(s->display);
  s->display_wrapper =
      static_cast<wl_display*>(wl_proxy_create_wrapper(s->display));
  wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(s->display_wrapper),
                     s->queue);
  s->registry = wl_display_get_registry(s->display_wrapper);
  wl_registry_add_listener(s->registry, &kRegistryListener, s);
  Roundtrip(s);
  if (s->manager != nullptr) {
    wp_color_manager_v1_add_listener(s->manager, &kManagerListener, s);
    Roundtrip(s);
  }
  return s;
}

// Undoes Connect, before any surface is made.
void Disconnect(VideoSurface* s) {
  if (s->compositor) wl_compositor_destroy(s->compositor);
  if (s->subcompositor) wl_subcompositor_destroy(s->subcompositor);
  if (s->viewporter) wp_viewporter_destroy(s->viewporter);
  if (s->manager) wp_color_manager_v1_destroy(s->manager);
  if (s->fractional_manager) {
    wp_fractional_scale_manager_v1_destroy(s->fractional_manager);
  }
  wl_registry_destroy(s->registry);
  wl_proxy_wrapper_destroy(s->display_wrapper);
  wl_display_flush(s->display);
  wl_event_queue_destroy(s->queue);
  delete s;
}

bool HasSubsurfaces(VideoSurface* s) {
  // Without a viewport the surface scales with wl_surface.set_buffer_scale,
  // which needs version 3.
  return s->compositor != nullptr && s->subcompositor != nullptr &&
         s->parent != nullptr &&
         (s->viewporter != nullptr ||
          wl_proxy_get_version(reinterpret_cast<wl_proxy*>(s->compositor)) >=
              3);
}

bool TakesPq(VideoSurface* s) {
  return s->manager != nullptr && s->parametric && s->perceptual && s->pq &&
         s->bt2020;
}

VideoSurface* CreateSurface(FlView* view) {
  GtkWidget* window = gtk_widget_get_toplevel(GTK_WIDGET(view));
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (!GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(window)) ||
      gdk_window == nullptr) {
    return nullptr;
  }
  VideoSurface* s = Connect(view, window, gdk_window);
  if (!HasSubsurfaces(s)) {
    g_warning("media_kit: SurfaceOutput: the compositor lacks subsurfaces");
    Disconnect(s);
    return nullptr;
  }

  s->surface = wl_compositor_create_surface(s->compositor);
  // Input belongs to the Flutter view above.
  wl_region* empty = wl_compositor_create_region(s->compositor);
  wl_surface_set_input_region(s->surface, empty);
  wl_region_destroy(empty);
  if (s->viewporter != nullptr) {
    s->viewport = wp_viewporter_get_viewport(s->viewporter, s->surface);
    if (s->fractional_manager != nullptr) {
      s->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(
          s->fractional_manager, s->surface);
      wp_fractional_scale_v1_add_listener(s->fractional,
                                          &kFractionalScaleListener, s);
    }
  }
  s->subsurface =
      wl_subcompositor_get_subsurface(s->subcompositor, s->surface, s->parent);
  wl_subsurface_place_below(s->subsurface, s->parent);
  wl_subsurface_set_desync(s->subsurface);

  if (TakesPq(s)) {
    s->color_surface = wp_color_manager_v1_get_surface(s->manager, s->surface);
    // The window's preferred description: the subsurface is on the same
    // output, and the window is already mapped there.
    s->feedback =
        wp_color_manager_v1_get_surface_feedback(s->manager, s->parent);
    wp_color_management_surface_feedback_v1_add_listener(
        s->feedback, &kFeedbackListener, s);
  } else {
    g_message("media_kit: SurfaceOutput: the compositor can't take PQ/BT.2020, video stays SDR");
  }
  return s;
}

// Geometry arrives in physical pixels relative to the Flutter view, as on
// Windows. The subsurface is placed in the window surface's logical
// coordinates, past the client-side decorations GTK draws.
bool PlaceSubsurface(VideoSurface* s) {
  const int scale = MAX(gtk_widget_get_scale_factor(s->view), 1);
  gint view_x = 0, view_y = 0;
  gtk_widget_translate_coordinates(s->view, s->window, 0, 0, &view_x, &view_y);
  const int position_x = view_x + s->geometry_x / scale;
  const int position_y = view_y + s->geometry_y / scale;
  if (position_x == s->position_x && position_y == s->position_y) {
    return false;
  }
  s->position_x = position_x;
  s->position_y = position_y;
  wl_subsurface_set_position(s->subsurface, position_x, position_y);
  // The position applies with the window surface's next commit.
  gtk_widget_queue_draw(s->view);
  return true;
}

void OnViewAllocated(GtkWidget*, GdkRectangle*, gpointer data) {
  auto* s = static_cast<VideoSurface*>(data);
  if (s->has_geometry && PlaceSubsurface(s)) {
    g_message("media_kit: SurfaceOutput: view moved, at %d,%d", s->position_x,
              s->position_y);
  }
}

void SetGeometry(VideoSurface* s, int x, int y, int width, int height) {
  const int scale = MAX(gtk_widget_get_scale_factor(s->view), 1);
  s->has_geometry = true;
  s->geometry_x = x;
  s->geometry_y = y;
  PlaceSubsurface(s);
  const int position_x = s->position_x;
  const int position_y = s->position_y;
  g_message("media_kit: SurfaceOutput: geometry %d,%d %dx%d px, scale %d, at %d,%d", x, y,
            width, height, scale, position_x, position_y);
  std::lock_guard<std::mutex> lock(s->mutex);
  s->scale = scale;
  s->logical_width = MAX(width / scale, 1);
  s->logical_height = MAX(height / scale, 1);
  if (s->viewport != nullptr) {
    s->buffer_width = MAX(width, 1);
    s->buffer_height = MAX(height, 1);
  } else {
    // wl_surface.set_buffer_scale needs a buffer that divides evenly.
    s->buffer_width = s->logical_width * scale;
    s->buffer_height = s->logical_height * scale;
  }
}

void Wake(VideoSurface* s) {
  if (s->wake_hook != nullptr) s->wake_hook(s->wake_data);
}
// --- As a target of another thread's context ------------------------------

// Tags the surface for what the compositor prefers, and tells the owner when
// that changes. |query| asks the compositor again instead of reusing the last
// answer.
void ApplyTargetOutput(VideoSurface* s, bool query) {
  if (query || !s->have_output) s->preferred_output = QueryOutput(s);
  Output wanted = s->preferred_output;
  if (!(wanted.hdr && TagPq(s, wanted))) {
    wanted = Output{};
    TagSdr(s);
  }
  g_message("media_kit: SurfaceOutput: output %s, peak %u",
            wanted.hdr ? "HDR" : "SDR", wanted.peak);
  if (!s->have_output || wanted != s->applied_output) {
    PostOutput(s, wanted.hdr, wanted.peak);
  }
  s->applied_output = wanted;
  s->have_output = true;
}

bool BindTarget(VideoSurface* s, EGLDisplay display, EGLContext context) {
  int depth = 8;
  EGLConfig config = ChooseConfig(display, &depth, EGL_OPENGL_ES2_BIT);
  if (config == nullptr) {
    g_warning("media_kit: SurfaceOutput: no window config for the context");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    if (s->buffer_width > 0 && s->buffer_height > 0) {
      s->target_width = s->buffer_width;
      s->target_height = s->buffer_height;
    }
  }
  s->target_window =
      wl_egl_window_create(s->surface, s->target_width, s->target_height);
  if (s->target_window != nullptr) {
    s->target_surface = eglCreateWindowSurface(
        display, config, reinterpret_cast<EGLNativeWindowType>(s->target_window),
        nullptr);
  }
  if (s->target_surface == EGL_NO_SURFACE ||
      !eglMakeCurrent(display, s->target_surface, s->target_surface, context)) {
    g_warning("media_kit: SurfaceOutput: binding failed (0x%x)", eglGetError());
    if (s->target_surface != EGL_NO_SURFACE) {
      eglDestroySurface(display, s->target_surface);
      s->target_surface = EGL_NO_SURFACE;
    }
    if (s->target_window != nullptr) {
      wl_egl_window_destroy(s->target_window);
      s->target_window = nullptr;
    }
    return false;
  }
  s->target_display = display;
  // Swaps never wait for a frame callback: mpv paces the frames.
  eglSwapInterval(display, 0);
  g_message("media_kit: SurfaceOutput: bound to the shared context, %d-bit, "
            "buffer %dx%d",
            depth, s->target_width, s->target_height);
  if (depth > 8) SetOwn(s, "dither-depth", std::to_string(depth));
  s->dest_width = s->dest_height = s->dest_scale = 0;
  s->target_mapped = false;
  s->target_dirty = true;
  s->have_output = false;
  ApplyTargetOutput(s, true);
  return true;
}

// Takes what the main thread changed and the compositor's events. False when
// nothing is to be drawn: hidden, unsized, or no new frame and nothing moved.
bool PrepareTarget(VideoSurface* s, bool new_frame, int* width, int* height) {
  bool visible, retarget;
  int logical_width, logical_height, scale, buffer_width, buffer_height;
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    visible = s->visible;
    retarget = s->retarget;
    s->retarget = false;
    logical_width = s->logical_width;
    logical_height = s->logical_height;
    scale = s->scale;
    buffer_width = s->buffer_width;
    buffer_height = s->buffer_height;
  }
  if (logical_width > 0 && logical_height > 0 &&
      (logical_width != s->dest_width || logical_height != s->dest_height ||
       scale != s->dest_scale)) {
    if (s->viewport != nullptr) {
      wp_viewport_set_destination(s->viewport, logical_width, logical_height);
    } else {
      wl_surface_set_buffer_scale(s->surface, scale);
    }
    s->dest_width = logical_width;
    s->dest_height = logical_height;
    s->dest_scale = scale;
    s->target_dirty = true;
  }
  wl_display_dispatch_queue_pending(s->display, s->queue);
  // GTK3 only knows whole scales: at 150% the view is drawn at 2x and the
  // compositor shrinks it. The surface's buffer follows the exact scale.
  if (s->preferred_scale > 0 && s->viewport != nullptr && logical_width > 0 &&
      logical_height > 0) {
    buffer_width = MAX((logical_width * s->preferred_scale + 60) / 120, 1);
    buffer_height = MAX((logical_height * s->preferred_scale + 60) / 120, 1);
  }
  if (buffer_width > 0 && buffer_height > 0 &&
      (buffer_width != s->target_width || buffer_height != s->target_height)) {
    s->target_width = buffer_width;
    s->target_height = buffer_height;
    wl_egl_window_resize(s->target_window, s->target_width, s->target_height,
                         0, 0);
    s->target_dirty = true;
    g_message("media_kit: SurfaceOutput: buffer %dx%d, scale %.3f",
              buffer_width, buffer_height,
              s->preferred_scale > 0 ? s->preferred_scale / 120.0 : scale);
  }
  if (s->preferred_changed) {
    s->preferred_changed = false;
    ApplyTargetOutput(s, true);
    s->target_dirty = true;
  } else if (retarget) {
    ApplyTargetOutput(s, false);
  }
  if (!visible || logical_width <= 0) {
    // Unmapped, so a stale frame doesn't show when it comes back.
    if (s->target_mapped) {
      wl_surface_attach(s->surface, nullptr, 0, 0);
      wl_surface_commit(s->surface);
      wl_display_flush(s->display);
      s->target_mapped = false;
    }
    s->target_dirty = true;
    return false;
  }
  *width = s->target_width;
  *height = s->target_height;
  return new_frame || s->target_dirty;
}

bool SwapTarget(VideoSurface* s) {
  if (!eglSwapBuffers(s->target_display, s->target_surface)) {
    g_warning("media_kit: SurfaceOutput: swap failed (0x%x)", eglGetError());
    return false;
  }
  s->target_mapped = true;
  s->target_dirty = false;
  return true;
}

void UnbindTarget(VideoSurface* s, EGLContext context) {
  if (s->target_display == EGL_NO_DISPLAY) return;
  // Off the screen first: untagged, its PQ pixels would show as SDR.
  wl_surface_attach(s->surface, nullptr, 0, 0);
  wl_surface_commit(s->surface);
  wl_display_flush(s->display);
  s->target_mapped = false;
  // mpv's options were put back before the texture's first frame; only the
  // surface's own description goes here.
  if (s->color_surface != nullptr) {
    wp_color_management_surface_v1_unset_image_description(s->color_surface);
  }
  // The context stays with the thread, without the surface.
  eglMakeCurrent(s->target_display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
  eglDestroySurface(s->target_display, s->target_surface);
  wl_egl_window_destroy(s->target_window);
  s->target_surface = EGL_NO_SURFACE;
  s->target_window = nullptr;
  s->target_display = EGL_NO_DISPLAY;
}


}  // namespace

struct _SurfaceOutput {
  VideoSurface* surface;
};

// --- Main thread --------------------------------------------------------------

SurfaceOutput* surface_output_new(FlView* view) {
  VideoSurface* s = CreateSurface(view);
  if (s == nullptr) return nullptr;
  s->owner = std::make_shared<Owner>();
  s->allocate_handler = g_signal_connect(s->view, "size-allocate",
                                         G_CALLBACK(OnViewAllocated), s);
  return new SurfaceOutput{s};
}

gboolean surface_output_probe(FlView* view,
                              gboolean* supported,
                              gboolean* hdr) {
  *supported = FALSE;
  *hdr = FALSE;
  GtkWidget* window = gtk_widget_get_toplevel(GTK_WIDGET(view));
  if (!GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(window))) {
    return TRUE;
  }
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window == nullptr) {
    return FALSE;
  }
  VideoSurface* s = Connect(view, window, gdk_window);
  *supported = HasSubsurfaces(s);
  *hdr = *supported && TakesPq(s);
  Disconnect(s);
  return TRUE;
}

void surface_output_free(SurfaceOutput* self) {
  VideoSurface* s = self->surface;
  s->owner->alive = false;
  g_signal_handler_disconnect(s->view, s->allocate_handler);
  if (s->client != nullptr) mpv_destroy(s->client);
  if (s->feedback) wp_color_management_surface_feedback_v1_destroy(s->feedback);
  if (s->color_surface) wp_color_management_surface_v1_destroy(s->color_surface);
  if (s->fractional) wp_fractional_scale_v1_destroy(s->fractional);
  if (s->viewport) wp_viewport_destroy(s->viewport);
  wl_subsurface_destroy(s->subsurface);
  wl_surface_destroy(s->surface);
  if (s->manager) wp_color_manager_v1_destroy(s->manager);
  if (s->fractional_manager) {
    wp_fractional_scale_manager_v1_destroy(s->fractional_manager);
  }
  if (s->viewporter) wp_viewporter_destroy(s->viewporter);
  wl_subcompositor_destroy(s->subcompositor);
  wl_compositor_destroy(s->compositor);
  wl_registry_destroy(s->registry);
  wl_proxy_wrapper_destroy(s->display_wrapper);
  wl_display_flush(s->display);
  wl_event_queue_destroy(s->queue);
  delete s;
  delete self;
}

void surface_output_set_listener(SurfaceOutput* self,
                                 SurfaceOutputChangedCallback changed,
                                 gpointer user_data) {
  self->surface->owner->changed = changed;
  self->surface->owner->user_data = user_data;
}

void surface_output_set_wake(SurfaceOutput* self,
                             void (*wake)(gpointer),
                             gpointer data) {
  self->surface->wake_hook = wake;
  self->surface->wake_data = data;
}

void surface_output_set_mpv(SurfaceOutput* self, mpv_handle* core) {
  VideoSurface* s = self->surface;
  s->mpv = core;
  s->client = mpv_create_client(core, "media_kit_surface");
  if (s->client == nullptr) {
    g_warning("media_kit: SurfaceOutput: no mpv client, using the app's");
    return;
  }
  // Only the replies to its own requests, so nothing piles up between them.
  for (int id = 1; id < 64; id++) {
    if (id != MPV_EVENT_SET_PROPERTY_REPLY) {
      mpv_request_event(s->client, static_cast<mpv_event_id>(id), 0);
    }
  }
}

void surface_output_set_restore(SurfaceOutput* self,
                                const gchar* const* keys,
                                const gchar* const* values,
                                guint count) {
  VideoSurface* s = self->surface;
  std::lock_guard<std::mutex> lock(s->mutex);
  s->restore.clear();
  for (guint i = 0; i < count; i++) {
    s->restore.emplace_back(keys[i], values[i] != nullptr ? values[i] : "auto");
  }
}

void surface_output_set_geometry(SurfaceOutput* self,
                                 gint x,
                                 gint y,
                                 gint width,
                                 gint height) {
  SetGeometry(self->surface, x, y, width, height);
  Wake(self->surface);
}

void surface_output_set_visible(SurfaceOutput* self, gboolean visible) {
  VideoSurface* s = self->surface;
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    s->visible = visible;
  }
  Wake(s);
}

void surface_output_retarget(SurfaceOutput* self) {
  VideoSurface* s = self->surface;
  // The app has just set mpv's options: those that differ from the surface's
  // own are the app's, and go back when the surface goes. Read before taking
  // the lock, since the core can be waiting on the rendering thread.
  std::vector<std::string> keys;
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    for (const auto& option : s->restore) keys.push_back(option.first);
  }
  std::vector<gchar*> current;
  for (const auto& key : keys) {
    current.push_back(s->mpv != nullptr
                          ? mpv_get_property_string(s->mpv, key.c_str())
                          : nullptr);
  }
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    for (size_t i = 0; i < keys.size(); i++) {
      if (current[i] == nullptr) continue;
      const auto own = s->own.find(keys[i]);
      if (own == s->own.end() || own->second != current[i]) {
        s->restore[i].second = current[i];
      }
    }
    s->retarget = true;
  }
  for (gchar* value : current) mpv_free(value);
  Wake(s);
}

// --- The rendering thread -------------------------------------------------------

gpointer surface_output_create_context(gpointer display) {
  int depth = 8;
  EGLConfig config = ChooseConfig(static_cast<EGLDisplay>(display), &depth);
  if (config == nullptr) return nullptr;
  const EGLint attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext context = eglCreateContext(static_cast<EGLDisplay>(display),
                                        config, EGL_NO_CONTEXT, attribs);
  return context == EGL_NO_CONTEXT ? nullptr : context;
}

gboolean surface_output_bind(SurfaceOutput* self,
                             gpointer display,
                             gpointer context) {
  return BindTarget(self->surface, static_cast<EGLDisplay>(display),
                    static_cast<EGLContext>(context));
}

gboolean surface_output_prepare(SurfaceOutput* self,
                                gboolean new_frame,
                                gint* width,
                                gint* height) {
  return PrepareTarget(self->surface, new_frame, width, height);
}

gboolean surface_output_swap(SurfaceOutput* self) {
  return SwapTarget(self->surface);
}

void surface_output_restore_options(SurfaceOutput* self) {
  VideoSurface* s = self->surface;
  std::vector<std::pair<std::string, std::string>> restore;
  {
    std::lock_guard<std::mutex> lock(s->mutex);
    restore = s->restore;
  }
  for (const auto& option : restore) {
    MpvSet(s, option.first.c_str(), option.second);
  }
}

void surface_output_unbind(SurfaceOutput* self, gpointer context) {
  UnbindTarget(self->surface, static_cast<EGLContext>(context));
}
