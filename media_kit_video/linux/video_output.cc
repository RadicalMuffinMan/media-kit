// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/video_output.h"
#include "include/media_kit_video/texture_gl.h"
#include "include/media_kit_video/texture_sw.h"

#include <epoxy/egl.h>
#include <epoxy/glx.h>
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>

#include <utility>

struct _VideoOutput {
  GObject parent_instance;
  TextureGL* texture_gl;
  EGLDisplay egl_display; /* EGL display for mpv rendering (shared with flutter). */
  EGLContext egl_context; /* Isolated EGL context (non-shared). */
  EGLSurface egl_surface; /* Place holder surface for activating egl context */
  guint8* pixel_buffer;
  TextureSW* texture_sw;
  GMutex mutex; /* Only used in S/W rendering. */
  mpv_handle* handle;
  mpv_render_context* render_context;
  gint64 width;
  gint64 height;
  VideoOutputConfiguration configuration;
  TextureUpdateCallback texture_update_callback;
  gpointer texture_update_callback_context;
  FlTextureRegistrar* texture_registrar;
  gboolean destroyed;
  gint64 last_frame_notification_us; /* Only touched on mpv's update callback. */
  gint frame_notification_pending;
  GMutex render_size_lock; /* Keeps width and height a matched pair. */
  gint render_width; /* Guarded by |render_size_lock|. */
  gint render_height;
  gint render_size_pending;
  gboolean shared_surface; /* mpv's context can also draw into a surface. */
};

G_DEFINE_TYPE(VideoOutput, video_output, G_TYPE_OBJECT)

static void video_output_set_render_size(VideoOutput* self,
                                         gint width,
                                         gint height);

/* An EGLImage that NVIDIA has left idle under Wayland stops presenting new
   frames, so a gap this long means the texture behind it has to be rebuilt. */
#define RENDER_IDLE_RECREATE_US (30 * G_USEC_PER_SEC)

static gboolean video_output_deliver_frame_notification(gpointer data) {
  VideoOutput* self = (VideoOutput*)data;
  g_atomic_int_set(&self->frame_notification_pending, 0);
  if (!self->destroyed && self->texture_gl != NULL) {
    fl_texture_registrar_mark_texture_frame_available(
        self->texture_registrar, FL_TEXTURE(self->texture_gl));
  }
  return G_SOURCE_REMOVE;
}

static void video_output_dispose(GObject* object) {
  VideoOutput* self = VIDEO_OUTPUT(object);
  // Can run twice: a frame notice the render thread posts while this runs
  // takes a reference, and GLib disposes again when that one is dropped.
  self->destroyed = TRUE;
  
  // mpv allows one mpv_render_* call at a time, so the render thread stops
  // first. That also frees mpv's EGL context for the cleanup below. An update
  // arriving meanwhile only sets a flag.
  if (self->texture_gl) {
    texture_gl_stop(self->texture_gl);
  }
  // Make sure that no more callbacks are invoked from mpv.
  if (self->render_context) {
    mpv_render_context_set_update_callback(self->render_context, NULL, NULL);
  }

  // H/W
  if (self->texture_gl) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_gl));
    
    // Save Flutter's current context before cleanup
    EGLDisplay current_display = eglGetCurrentDisplay();
    EGLContext flutter_context = eglGetCurrentContext();
    EGLSurface flutter_draw_surface = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface flutter_read_surface = eglGetCurrentSurface(EGL_READ);
    
    // A GLX context GDK left current would make eglMakeCurrent below fail,
    // and mpv would then free its GL objects in Flutter's context instead.
    GdkGLContext* saved_gdk_context = NULL;
    if (flutter_context == EGL_NO_CONTEXT && self->egl_context != EGL_NO_CONTEXT) {
      saved_gdk_context = gdk_gl_context_get_current();
      gdk_gl_context_clear_current();
    }
    
    // Free mpv_render_context with our own isolated EGL context
    if (self->render_context != NULL) {
      if (self->egl_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, self->egl_context);
      }
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
      
      // Restore Flutter's context
      if (flutter_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(current_display, flutter_draw_surface, flutter_read_surface, flutter_context);
      } else if (self->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      }
    }
    
    if (saved_gdk_context != NULL) {
      gdk_gl_context_make_current(saved_gdk_context);
    }
    
    // Clean up EGL resources
    if (self->egl_context != EGL_NO_CONTEXT) {
      eglDestroyContext(self->egl_display, self->egl_context);
      self->egl_context = EGL_NO_CONTEXT;
    }
    
    g_object_unref(self->texture_gl);
    self->texture_gl = NULL;
  }
  // S/W
  if (self->texture_sw) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_sw));
    g_free(self->pixel_buffer);
    self->pixel_buffer = NULL;
    g_object_unref(self->texture_sw);
    self->texture_sw = NULL;
    if (self->render_context != NULL) {
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
    }
  }
  
  G_OBJECT_CLASS(video_output_parent_class)->dispose(object);
}

static void video_output_finalize(GObject* object) {
  VideoOutput* self = VIDEO_OUTPUT(object);
  g_mutex_clear(&self->mutex);
  g_mutex_clear(&self->render_size_lock);
  G_OBJECT_CLASS(video_output_parent_class)->finalize(object);
}

static void video_output_class_init(VideoOutputClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = video_output_dispose;
  G_OBJECT_CLASS(klass)->finalize = video_output_finalize;
}

static void video_output_init(VideoOutput* self) {
  self->texture_gl = NULL;
  self->egl_display = EGL_NO_DISPLAY;
  self->egl_context = EGL_NO_CONTEXT;
  self->egl_surface = EGL_NO_SURFACE;
  self->texture_sw = NULL;
  self->pixel_buffer = NULL;
  self->handle = NULL;
  self->render_context = NULL;
  self->width = 0;
  self->height = 0;
  self->configuration = VideoOutputConfiguration{};
  self->texture_update_callback = NULL;
  self->texture_update_callback_context = NULL;
  self->texture_registrar = NULL;
  self->destroyed = FALSE;
  self->last_frame_notification_us = 0;
  self->frame_notification_pending = 0;
  g_mutex_init(&self->render_size_lock);
  self->render_width = 0;
  self->render_height = 0;
  self->render_size_pending = 0;
  self->shared_surface = FALSE;
  g_mutex_init(&self->mutex);
}

/* On X11 GTK creates its GL context through GLX, so the thread that builds a
   VideoOutput has no current EGL context. Fall back to an EGL display made
   from GDK's own native display, which Mesa shares with Flutter's renderer. */
static EGLDisplay video_output_open_egl_display() {
  /* epoxy refuses to dispatch EGL 1.5 entry points before a display exists,
     so resolve the platform display call straight from libEGL. */
  typedef EGLDisplay (*GetPlatformDisplayFn)(EGLenum, void*, const EGLint*);
  typedef EGLDisplay (*GetPlatformDisplayExtFn)(EGLenum, void*, const EGLint*);
  GetPlatformDisplayFn get_display =
      (GetPlatformDisplayFn)eglGetProcAddress("eglGetPlatformDisplay");
  if (get_display == NULL) {
    get_display =
        (GetPlatformDisplayExtFn)eglGetProcAddress("eglGetPlatformDisplayEXT");
  }
  if (get_display == NULL) {
    return EGL_NO_DISPLAY;
  }
  GdkDisplay* gdk_display = gdk_display_get_default();
  EGLDisplay display = EGL_NO_DISPLAY;
  if (GDK_IS_WAYLAND_DISPLAY(gdk_display)) {
    display = get_display(0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */,
                          gdk_wayland_display_get_wl_display(gdk_display), NULL);
  } else if (GDK_IS_X11_DISPLAY(gdk_display)) {
    display = get_display(0x31D5 /* EGL_PLATFORM_X11_KHR */,
                          gdk_x11_display_get_xdisplay(gdk_display), NULL);
  }
  if (display == EGL_NO_DISPLAY) {
    return EGL_NO_DISPLAY;
  }
  EGLint major = 0, minor = 0;
  if (!eglInitialize(display, &major, &minor)) {
    return EGL_NO_DISPLAY;
  }
  return display;
}

static void video_output_restore_egl(EGLDisplay display,
                                     EGLSurface draw,
                                     EGLSurface read,
                                     EGLContext context,
                                     EGLDisplay own_display) {
  if (context != EGL_NO_CONTEXT) {
    eglMakeCurrent(display, draw, read, context);
  } else if (own_display != EGL_NO_DISPLAY) {
    eglMakeCurrent(own_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  }
}

VideoOutput* video_output_new(FlTextureRegistrar* texture_registrar,
                              FlView* view,
                              gint64 handle,
                              VideoOutputConfiguration configuration) {
  VideoOutput* self = VIDEO_OUTPUT(g_object_new(video_output_get_type(), NULL));
  self->texture_registrar = texture_registrar;
  self->handle = (mpv_handle*)handle;
  self->width = configuration.width;
  self->height = configuration.height;
  self->configuration = configuration;
  if (configuration.width > 0 && configuration.height > 0) {
    self->render_width = (gint)configuration.width;
    self->render_height = (gint)configuration.height;
  }
#ifndef MPV_RENDER_API_TYPE_SW
  // MPV_RENDER_API_TYPE_SW must be available for S/W rendering.
  if (!self->configuration.enable_hardware_acceleration) {
    g_printerr("media_kit: VideoOutput: S/W rendering is not supported.\n");
  }
  self->configuration.enable_hardware_acceleration = TRUE;
#endif
  mpv_set_option_string(self->handle, "video-sync", "audio");
  // Causes frame drops with `pulse` audio output. (SlotSun/dart_simple_live#42)
  // mpv_set_option_string(self->handle, "video-timing-offset", "0");
  gboolean hardware_acceleration_supported = FALSE;
  if (self->configuration.enable_hardware_acceleration) {
    // Get Flutter's current EGL display (DO NOT share context)
    EGLDisplay flutter_display = eglGetCurrentDisplay();
    EGLContext flutter_context = eglGetCurrentContext();
    EGLSurface flutter_draw_surface = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface flutter_read_surface = eglGetCurrentSurface(EGL_READ);
    
    self->egl_display = EGL_NO_DISPLAY;
    EGLConfig config = NULL;
    GdkGLContext* saved_gdk_context = NULL;
    if (flutter_display != EGL_NO_DISPLAY && flutter_context != EGL_NO_CONTEXT) {
      self->egl_display = flutter_display;
    } else {
      g_print("media_kit: VideoOutput: No current EGL context, using GDK's display.\n");
      self->egl_display = video_output_open_egl_display();
    }

    if (self->egl_display != EGL_NO_DISPLAY) {
      // Bind OpenGL ES API (Flutter uses OpenGL ES on Linux)
      eglBindAPI(EGL_OPENGL_ES_API);

      EGLint num_configs = 0;
      EGLint config_id = 0;
      if (flutter_context != EGL_NO_CONTEXT &&
          eglQueryContext(self->egl_display, flutter_context, EGL_CONFIG_ID, &config_id)) {
        EGLint config_attribs[] = { EGL_CONFIG_ID, config_id, EGL_NONE };
        if (!eglChooseConfig(self->egl_display, config_attribs, &config, 1, &num_configs) || num_configs == 0) {
          config = NULL;
        }
      }
      if (config == NULL) {
        EGLint config_attribs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            EGL_NONE,
        };
        if (!eglChooseConfig(self->egl_display, config_attribs, &config, 1, &num_configs) || num_configs == 0) {
          config = NULL;
        }
      }

      if (config != NULL) {        
        // Create an isolated EGL context (NOT shared with Flutter)
        // This prevents OpenGL state pollution and resource contention
        EGLint context_attribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE,
        };
        
        // Without a config the same context can also draw into a 10-bit
        // window surface, so the surface output switches by target alone.
        // Only for an app that asked for the surface output;
        // MEDIA_KIT_SURFACE_SHARED=0 keeps the configured context even then.
        self->shared_surface =
            self->configuration.enable_surface_output &&
            GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()) &&
            epoxy_has_egl_extension(self->egl_display,
                                    "EGL_KHR_no_config_context") &&
            g_strcmp0(g_getenv("MEDIA_KIT_SURFACE_SHARED"), "0") != 0;
        if (self->shared_surface) {
          self->egl_context =
              eglCreateContext(self->egl_display, (EGLConfig)0 /* EGL_NO_CONFIG_KHR */,
                               EGL_NO_CONTEXT, context_attribs);
          if (self->egl_context == EGL_NO_CONTEXT) {
            self->shared_surface = FALSE;
          }
        }
        if (!self->shared_surface) {
          self->egl_context = eglCreateContext(self->egl_display, config,
                                               EGL_NO_CONTEXT, context_attribs);
        }
        if (self->configuration.enable_surface_output) {
          g_print("media_kit: VideoOutput: %s EGL context.\n",
                  self->shared_surface ? "Config-less" : "Configured");
        }
        
        if (self->egl_context != EGL_NO_CONTEXT) {
          // A GLX context that GDK left current on this thread makes Mesa
          // reject eglMakeCurrent with EGL_BAD_ACCESS, so it's set aside and
          // handed back once the EGL work is done.
          if (flutter_context == EGL_NO_CONTEXT) {
            saved_gdk_context = gdk_gl_context_get_current();
            gdk_gl_context_clear_current();
          }
          // Make our isolated context current for initialization (surfaceless)
          if (eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, self->egl_context)) {
            // Create texture with our isolated context
            self->texture_gl = texture_gl_new(self);
            
            if (fl_texture_registrar_register_texture(
                    texture_registrar, FL_TEXTURE(self->texture_gl))) {
              // Initialize mpv with our isolated EGL context
              mpv_opengl_init_params gl_init_params{
                  [](auto, auto name) {
                    return (void*)eglGetProcAddress(name);
                  },
                  NULL,
              };
              
              mpv_render_param params[] = {
                  {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
                  {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, (void*)&gl_init_params},
                  {MPV_RENDER_PARAM_INVALID, (void*)0},
                  {MPV_RENDER_PARAM_INVALID, (void*)0},
              };
              
              // VAAPI acceleration requires passing X11/Wayland display
              GdkDisplay* display = gdk_display_get_default();
              if (GDK_IS_WAYLAND_DISPLAY(display)) {
                params[2].type = MPV_RENDER_PARAM_WL_DISPLAY;
                params[2].data = gdk_wayland_display_get_wl_display(display);
              } else if (GDK_IS_X11_DISPLAY(display)) {
                params[2].type = MPV_RENDER_PARAM_X11_DISPLAY;
                params[2].data = gdk_x11_display_get_xdisplay(display);
              }
              
              if (mpv_render_context_create(&self->render_context, self->handle, params) == 0) {
                mpv_render_context_set_update_callback(
                    self->render_context,
                    [](void* data) {
                      VideoOutput* self = (VideoOutput*)data;
                      if (self->destroyed) {
                        return;
                      }
                      const gint64 now = g_get_monotonic_time();
                      if (self->last_frame_notification_us > 0 &&
                          now - self->last_frame_notification_us >=
                              RENDER_IDLE_RECREATE_US) {
                        texture_gl_recreate_after_idle(self->texture_gl);
                      }
                      self->last_frame_notification_us = now;
                      texture_gl_request_render(self->texture_gl);
                    },
                    self);
                hardware_acceleration_supported = TRUE;
                g_print("media_kit: VideoOutput: H/W rendering with isolated EGL context.\n");
              } else {
                g_printerr("media_kit: VideoOutput: Failed to create mpv_render_context.\n");
              }
            } else {
              g_printerr("media_kit: VideoOutput: Failed to register texture.\n");
            }
            
            video_output_restore_egl(flutter_display, flutter_draw_surface,
                                     flutter_read_surface, flutter_context,
                                     self->egl_display);
            // Only now is mpv's EGL context free to move to its thread.
            if (hardware_acceleration_supported) {
              texture_gl_start(self->texture_gl);
            }
          } else {
            g_printerr("media_kit: VideoOutput: Failed to make isolated EGL context current. Error: 0x%x\n", eglGetError());
          }
        } else {
          g_printerr("media_kit: VideoOutput: Failed to create isolated EGL context. Error: 0x%x\n", eglGetError());
        }
      } else {
        g_printerr("media_kit: VideoOutput: Could not obtain Flutter's EGL config.\n");
      }
      if (saved_gdk_context != NULL) {
        gdk_gl_context_make_current(saved_gdk_context);
      }
    } else {
      g_printerr("media_kit: VideoOutput: Could not get an EGL display.\n");
    }
  }
#ifdef MPV_RENDER_API_TYPE_SW
  if (!hardware_acceleration_supported) {
    g_printerr("media_kit: VideoOutput: S/W rendering.\n");
    // H/W rendering failed. Fallback to S/W rendering.
    self->pixel_buffer = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
    self->texture_gl = NULL;
    self->texture_sw = texture_sw_new(self);
    if (fl_texture_registrar_register_texture(texture_registrar,
                                              FL_TEXTURE(self->texture_sw))) {
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
          {MPV_RENDER_PARAM_INVALID, (void*)0},
      };
      if (mpv_render_context_create(&self->render_context, self->handle,
                                    params) == 0) {
        mpv_render_context_set_update_callback(
            self->render_context,
            [](void* data) {
              gdk_threads_add_idle(
                  [](gpointer data) -> gboolean {
                    VideoOutput* self = (VideoOutput*)data;
                    if (self->destroyed) {
                      return FALSE;
                    }
                    g_mutex_lock(&self->mutex);
                    gint64 width = video_output_get_width(self);
                    gint64 height = video_output_get_height(self);
                    if (width > 0 && height > 0) {
                      gint32 size[]{(gint32)width, (gint32)height};
                      gint32 pitch = 4 * (gint32)width;
                      mpv_render_param params[]{
                          {MPV_RENDER_PARAM_SW_SIZE, size},
                          {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgb0"},
                          {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
                          {MPV_RENDER_PARAM_SW_POINTER, self->pixel_buffer},
                          {MPV_RENDER_PARAM_INVALID, (void*)0},
                      };
                      mpv_render_context_render(self->render_context, params);
                      fl_texture_registrar_mark_texture_frame_available(
                          self->texture_registrar,
                          FL_TEXTURE(self->texture_sw));
                    }
                    g_mutex_unlock(&self->mutex);
                    return FALSE;
                  },
                  data);
            },
            self);
      }
    }
  }
#endif
  return self;
}

void video_output_set_texture_update_callback(
    VideoOutput* self,
    TextureUpdateCallback texture_update_callback,
    gpointer texture_update_callback_context) {
  self->texture_update_callback = texture_update_callback;
  self->texture_update_callback_context = texture_update_callback_context;
  // Notify initial dimensions as (1, 1) if |width| & |height| are 0 i.e.
  // texture & video frame size is based on playing file's resolution. This
  // will make sure that `Texture` widget on Flutter's widget tree is actually
  // mounted & |fl_texture_registrar_mark_texture_frame_available| actually
  // invokes the |TextureGL| or |TextureSW| callbacks. Otherwise it will be a
  // never ending deadlock where no video frames are ever rendered.
  gint64 texture_id = video_output_get_texture_id(self);
  if (self->width == 0 || self->height == 0) {
    self->texture_update_callback(texture_id, 1, 1,
                                  self->texture_update_callback_context);
  } else {
    self->texture_update_callback(texture_id, self->width, self->height,
                                  self->texture_update_callback_context);
  }
}

void video_output_set_size(VideoOutput* self, gint64 width, gint64 height) {
  // Ideally, a mutex should be used here & |video_output_get_width| +
  // |video_output_get_height|. However, that is throwing everything into a
  // deadlock. Flutter itself seems to have some synchronization mechanism in
  // rendering & platform channels AFAIK.

  // H/W
  if (self->texture_gl) {
    self->width = width;
    self->height = height;
    if (width > 0 && height > 0) {
      video_output_set_render_size(self, (gint)width, (gint)height);
      // Paused, mpv sends no further frame, so redraw at the new size now.
      texture_gl_request_redraw(self->texture_gl);
    } else {
      // Back to the video's own size, which only mpv knows.
      video_output_set_render_size(self, 0, 0);
      video_output_request_render_size(self);
    }
  }
  // S/W
  if (self->texture_sw) {
    self->width = CLAMP(width, 0, SW_RENDERING_MAX_WIDTH);
    self->height = CLAMP(height, 0, SW_RENDERING_MAX_HEIGHT);
  }
}

mpv_render_context* video_output_get_render_context(VideoOutput* self) {
  return self->render_context;
}

gboolean video_output_supports_shared_surface(VideoOutput* self) {
  return self->shared_surface && self->texture_gl != NULL;
}

gboolean video_output_wants_surface(VideoOutput* self) {
  return self->configuration.enable_surface_output;
}

void video_output_set_surface(VideoOutput* self,
                              SurfaceOutput* surface,
                              SurfaceOutputResultCallback done,
                              gpointer data) {
  texture_gl_set_surface(self->texture_gl, surface, done, data);
}

void video_output_notify_first_frame(VideoOutput* self,
                                     SurfaceOutputResultCallback done,
                                     gpointer data) {
  if (self->texture_gl != NULL) {
    texture_gl_notify_first_frame(self->texture_gl, done, data);
    return;
  }
  // The software path: nothing to wait for.
  using Notice = std::pair<SurfaceOutputResultCallback, gpointer>;
  g_idle_add(
      [](gpointer pair) -> gboolean {
        auto* notice = static_cast<Notice*>(pair);
        notice->first(TRUE, notice->second);
        delete notice;
        return G_SOURCE_REMOVE;
      },
      new Notice(done, data));
}

EGLDisplay video_output_get_egl_display(VideoOutput* self) {
  return self->egl_display;
}

EGLContext video_output_get_egl_context(VideoOutput* self) {
  return self->egl_context;
}

EGLSurface video_output_get_egl_surface(VideoOutput* self) {
  return self->egl_surface;
}

guint8* video_output_get_pixel_buffer(VideoOutput* self) {
  return self->pixel_buffer;
}

gint64 video_output_get_width(VideoOutput* self) {
  // Fixed width.
  if (self->width) {
    return self->width;
  }

  // Video resolution dependent width.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params;
  mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE, &params);

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
    mpv_free_node_contents(&params);
  }

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return SW_RENDERING_MAX_WIDTH;
    }
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return width / height * SW_RENDERING_MAX_HEIGHT;
    }
  }

  return width;
}

gint64 video_output_get_height(VideoOutput* self) {
  // Fixed height.
  if (self->width) {
    return self->height;
  }

  // Video resolution dependent height.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params;
  mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE, &params);

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
    mpv_free_node_contents(&params);
  }

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return SW_RENDERING_MAX_HEIGHT;
    }
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return height / width * SW_RENDERING_MAX_WIDTH;
    }
  }

  return height;
}

gint64 video_output_get_texture_id(VideoOutput* self) {
  // H/W
  if (self->texture_gl) {
    return (gint64)self->texture_gl;
  }
  // S/W
  if (self->texture_sw) {
    return (gint64)self->texture_sw;
  }
  g_assert_not_reached();
  return -1;
}

void video_output_notify_texture_update(VideoOutput* self) {
  gint64 id = video_output_get_texture_id(self);
  gint64 width = video_output_get_width(self);
  gint64 height = video_output_get_height(self);
  gpointer context = self->texture_update_callback_context;
  if (self->texture_update_callback != NULL) {
    self->texture_update_callback(id, width, height, context);
  }
}

void video_output_get_render_size(VideoOutput* self, gint* width, gint* height) {
  g_mutex_lock(&self->render_size_lock);
  *width = self->render_width;
  *height = self->render_height;
  g_mutex_unlock(&self->render_size_lock);
}

static void video_output_set_render_size(VideoOutput* self,
                                         gint width,
                                         gint height) {
  g_mutex_lock(&self->render_size_lock);
  self->render_width = width;
  self->render_height = height;
  g_mutex_unlock(&self->render_size_lock);
}

static gboolean video_output_resolve_render_size(gpointer data) {
  VideoOutput* self = (VideoOutput*)data;
  g_atomic_int_set(&self->render_size_pending, 0);
  if (self->destroyed || self->texture_gl == NULL) {
    return G_SOURCE_REMOVE;
  }
  // Asks mpv's core, so it must not run on the render thread: the core can be
  // waiting on mpv's video thread, which waits on the render thread. Only
  // needed until the first SetSize: NativeVideoController calls SetSize with
  // the video's own size whenever mpv's video-params change.
  const gint64 width = video_output_get_width(self);
  const gint64 height = video_output_get_height(self);
  if (width > 0 && height > 0) {
    video_output_set_render_size(self, (gint)width, (gint)height);
    texture_gl_request_render(self->texture_gl);
  }
  // Otherwise mpv has no video yet, and its next frame asks again.
  return G_SOURCE_REMOVE;
}

void video_output_request_render_size(VideoOutput* self) {
  if (g_atomic_int_compare_and_exchange(&self->render_size_pending, 0, 1)) {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, video_output_resolve_render_size,
                    g_object_ref(self), g_object_unref);
  }
}

void video_output_post_frame_available(VideoOutput* self) {
  /* Flutter has to be told on the main thread. The reference keeps this
     output alive until it runs. An idle source, never an invoke: with no
     thread owning the main context (at exit), g_main_context_invoke would run
     the callback right here on the render thread. */
  if (g_atomic_int_compare_and_exchange(&self->frame_notification_pending, 0,
                                        1)) {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE,
                    video_output_deliver_frame_notification, g_object_ref(self),
                    g_object_unref);
  }
}

static gboolean video_output_deliver_texture_update(gpointer data) {
  VideoOutput* self = (VideoOutput*)data;
  if (!self->destroyed) {
    video_output_notify_texture_update(self);
  }
  return G_SOURCE_REMOVE;
}

void video_output_post_texture_update(VideoOutput* self) {
  g_idle_add_full(G_PRIORITY_DEFAULT, video_output_deliver_texture_update,
                  g_object_ref(self), g_object_unref);
}
