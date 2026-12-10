// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef VIDEO_OUTPUT_MANAGER_H_
#define VIDEO_OUTPUT_MANAGER_H_

#include "video_output.h"

#define VIDEO_OUTPUT_MANAGER_TYPE (video_output_manager_get_type())

// Creates & disposes |VideoOutput| instances for video embedding.
G_DECLARE_FINAL_TYPE(VideoOutputManager,
                     video_output_manager,
                     VIDEO_OUTPUT_MANAGER,
                     VIDEO_OUTPUT_MANAGER,
                     GObject)

#define VIDEO_OUTPUT_MANAGER(obj)                                     \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), video_output_manager_get_type(), \
                              VideoOutputManager))

VideoOutputManager* video_output_manager_new(
    FlTextureRegistrar* texture_registrar,
    FlView* view);

/**
 * @brief Creates a new |VideoOutput| instance for given |handle|.
 *
 * @param self |VideoOutputManager| reference.
 * @param handle |mpv_handle| reference casted to gint64.
 * @param width Preferred width of the video. Pass `NULL` for using texture
 * dimensions based on video's resolution.
 * @param height Preferred height of the video. Pass `NULL` for using texture
 * dimensions based on video's resolution.
 * @param enable_hardware_acceleration Whether to enable hardware acceleration.
 * @param texture_update_callback Callback invoked when the texture ID updates
 * i.e. video dimensions changes.
 * @param texture_update_callback_context Context passed to
 * |texture_update_callback|.
 */
void video_output_manager_create(VideoOutputManager* self,
                                 gint64 handle,
                                 VideoOutputConfiguration configuration,
                                 TextureUpdateCallback texture_update_callback,
                                 gpointer texture_update_callback_context);

/**
 * @brief Sets the required video output size. This forces |VideoOutput| to
 * resize the internal OpenGL surface / texture.
 *
 * @param texture_registrar |FlTextureRegistrar| reference.
 * @param width Preferred width of the video. Pass `NULL` for using texture
 * dimensions based on video's resolution.
 * @param height Preferred height of the video. Pass `NULL` for using texture
 * dimensions based on video's resolution.
 */
void video_output_manager_set_size(VideoOutputManager* self,
                                   gint64 handle,
                                   gint64 width,
                                   gint64 height);

/**
 * @brief Disposes |VideoOutput| instance for given |handle|.
 *
 * @param self |VideoOutputManager| reference.
 * @param handle |mpv_handle| reference casted to gint64.
 */
void video_output_manager_dispose(VideoOutputManager* self, gint64 handle);

// Told when a surface output settles on HDR (at |peak| nits) or SDR.
typedef void (*SurfaceOutputListener)(gint64 handle,
                                      gboolean hdr,
                                      guint32 peak,
                                      gpointer context);

void video_output_manager_set_surface_listener(VideoOutputManager* self,
                                               SurfaceOutputListener listener,
                                               gpointer context);

/**
 * @brief Moves the output for |handle| between Flutter's texture and a Wayland
 * subsurface below the view, which can carry HDR. |result| is FALSE when the
 * surface could not be set up; the texture then stays.
 */
void video_output_manager_set_surface_output(VideoOutputManager* self,
                                             gint64 handle,
                                             gboolean on,
                                             SurfaceOutputResultCallback result,
                                             gpointer context);

/**
 * @brief Where the surface goes, in physical pixels relative to the view.
 */
void video_output_manager_set_surface_geometry(VideoOutputManager* self,
                                               gint64 handle,
                                               gint x,
                                               gint y,
                                               gint width,
                                               gint height);

void video_output_manager_set_surface_visible(VideoOutputManager* self,
                                              gint64 handle,
                                              gboolean visible);

/**
 * @brief Has the surface set mpv's target-* options again, after something
 * (a user mpv.conf) overwrote them.
 */
void video_output_manager_retarget_surface(VideoOutputManager* self,
                                           gint64 handle);

/**
 * @brief Whether a surface output can be set up at all: Wayland, with
 * subsurfaces, and an EGL driver that makes contexts without a config
 * (EGL_KHR_no_config_context).
 */
gboolean video_output_manager_surface_supported(VideoOutputManager* self);

/**
 * @brief Whether the surface output can also carry HDR: the compositor takes
 * PQ/BT.2020 through color-management-v1. Says nothing about whether the
 * screen the window is on is in HDR mode.
 */
gboolean video_output_manager_surface_hdr_supported(VideoOutputManager* self);

#endif
