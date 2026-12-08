// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/surface_thread.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gdk/gdkwayland.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <memory>

namespace {

// Lets the started notice find out the thread was stopped meanwhile.
struct Owner {
  bool alive = true;
  SurfaceOutputResultCallback started = nullptr;
  SurfaceOutputResultCallback framed = nullptr;
  gpointer data = nullptr;
};

struct StartedNotice {
  std::shared_ptr<Owner> owner;
  bool framed;
  bool ok;
};

using GetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLint*);

EGLDisplay OpenEglDisplay() {
  auto get = reinterpret_cast<GetPlatformDisplay>(
      eglGetProcAddress("eglGetPlatformDisplay"));
  if (get == nullptr) {
    get = reinterpret_cast<GetPlatformDisplay>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
  }
  if (get == nullptr) return EGL_NO_DISPLAY;
  return get(EGL_PLATFORM_WAYLAND_KHR,
             gdk_wayland_display_get_wl_display(gdk_display_get_default()),
             nullptr);
}

void* GetProcAddress(void*, const char* name) {
  return reinterpret_cast<void*>(eglGetProcAddress(name));
}

}  // namespace

struct _SurfaceThread {
  SurfaceOutput* surface;
  mpv_handle* mpv;
  std::shared_ptr<Owner> owner;
  GThread* thread;
  GMutex lock;
  GCond cond;
  // Under |lock|.
  gboolean wake;
  gboolean quit;
};

static void surface_thread_wake(gpointer data) {
  auto* self = static_cast<SurfaceThread*>(data);
  g_mutex_lock(&self->lock);
  self->wake = TRUE;
  g_cond_signal(&self->cond);
  g_mutex_unlock(&self->lock);
}

static void surface_thread_post(SurfaceThread* self, bool framed, gboolean ok) {
  g_idle_add(
      [](gpointer data) -> gboolean {
        auto* notice = static_cast<StartedNotice*>(data);
        Owner* owner = notice->owner.get();
        SurfaceOutputResultCallback callback =
            notice->framed ? owner->framed : owner->started;
        if (owner->alive && callback != nullptr) {
          callback(notice->ok, owner->data);
        }
        delete notice;
        return G_SOURCE_REMOVE;
      },
      new StartedNotice{self->owner, framed, ok != FALSE});
}

static gpointer surface_thread_run(gpointer data) {
  auto* self = static_cast<SurfaceThread*>(data);
  EGLDisplay display = OpenEglDisplay();
  EGLContext context = EGL_NO_CONTEXT;
  mpv_render_context* render = nullptr;
  gboolean bound = FALSE;

  EGLint major = 0, minor = 0;
  if (display != EGL_NO_DISPLAY && eglInitialize(display, &major, &minor) &&
      eglBindAPI(EGL_OPENGL_ES_API)) {
    context = surface_output_create_context(display);
  }
  if (context != EGL_NO_CONTEXT) {
    bound = surface_output_bind(self->surface, display, context);
  }
  if (bound) {
    mpv_opengl_init_params gl_params{GetProcAddress, nullptr};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE,
         const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_params},
        // VA-API interop needs the display the context lives on.
        {MPV_RENDER_PARAM_WL_DISPLAY,
         gdk_wayland_display_get_wl_display(gdk_display_get_default())},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    if (mpv_render_context_create(&render, self->mpv, params) < 0) {
      render = nullptr;
    }
  }
  g_message("media_kit: SurfaceThread: %s, EGL %d.%d",
            render != nullptr ? "up" : "FAILED", major, minor);
  if (render != nullptr) {
    mpv_render_context_set_update_callback(render, surface_thread_wake, self);
  }
  surface_thread_post(self, false, render != nullptr);

  // A new render context has no frame until mpv brings its video output up
  // again, which takes a keyframe: the switch is answered once one is shown.
  bool framed = false;
  while (render != nullptr) {
    g_mutex_lock(&self->lock);
    // The timeout keeps the compositor's events taken while paused: an output
    // switching HDR on or off.
    const gint64 until = g_get_monotonic_time() + 500 * G_TIME_SPAN_MILLISECOND;
    while (!self->wake && !self->quit &&
           g_cond_wait_until(&self->cond, &self->lock, until)) {
    }
    const gboolean quit = self->quit;
    self->wake = FALSE;
    g_mutex_unlock(&self->lock);
    if (quit) break;

    const uint64_t flags = mpv_render_context_update(render);
    const gboolean new_frame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;
    gint width = 0, height = 0;
    if (!surface_output_prepare(self->surface, new_frame, &width, &height)) {
      if (new_frame && !framed) {
        // Hidden: mpv has its frame, just not drawn.
        framed = true;
        surface_thread_post(self, true, TRUE);
      }
      if (new_frame) {
        // Hidden: taken without drawing, or mpv holds it and stalls.
        int skip = 1;
        mpv_render_param skip_params[] = {
            {MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        mpv_render_context_render(render, skip_params);
        mpv_render_context_report_swap(render);
      }
      continue;
    }
    mpv_opengl_fbo fbo{0, width, height, 0};
    int flip_y = 1;
    mpv_render_param render_params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context_render(render, render_params);
    if (surface_output_swap(self->surface)) {
      mpv_render_context_report_swap(render);
      if (new_frame && !framed) {
        framed = true;
        surface_thread_post(self, true, TRUE);
      }
    }
  }

  if (render != nullptr) {
    mpv_render_context_set_update_callback(render, nullptr, nullptr);
    mpv_render_context_free(render);
  }
  if (bound) {
    // Binding set mpv's options for the surface, even when no render context
    // came of it: the texture would go on rendering for them.
    surface_output_restore_options(self->surface);
    surface_output_unbind(self->surface, context);
  }
  if (context != EGL_NO_CONTEXT) {
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
  }
  eglReleaseThread();
  return nullptr;
}

SurfaceThread* surface_thread_start(SurfaceOutput* surface,
                                    mpv_handle* handle,
                                    SurfaceOutputResultCallback started,
                                    SurfaceOutputResultCallback framed,
                                    gpointer data) {
  auto* self = new SurfaceThread();
  self->surface = surface;
  self->mpv = handle;
  self->owner = std::make_shared<Owner>();
  self->owner->started = started;
  self->owner->framed = framed;
  self->owner->data = data;
  g_mutex_init(&self->lock);
  g_cond_init(&self->cond);
  self->wake = TRUE;
  self->quit = FALSE;
  surface_output_set_wake(surface, surface_thread_wake, self);
  self->thread = g_thread_new("media_kit_surface", surface_thread_run, self);
  return self;
}

void surface_thread_stop(SurfaceThread* self) {
  self->owner->alive = false;
  surface_output_set_wake(self->surface, nullptr, nullptr);
  g_mutex_lock(&self->lock);
  self->quit = TRUE;
  g_cond_signal(&self->cond);
  g_mutex_unlock(&self->lock);
  // mpv's vo is already off the render context, so nothing in mpv waits on
  // this thread, and its swaps never wait on a frame callback.
  g_thread_join(self->thread);
  g_cond_clear(&self->cond);
  g_mutex_clear(&self->lock);
  delete self;
}
