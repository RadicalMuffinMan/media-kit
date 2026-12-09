/// This file is a part of media_kit (https://github.com/media-kit/media-kit).
///
/// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
/// All rights reserved.
/// Use of this source code is governed by MIT license that can be found in the LICENSE file.
import 'dart:async';
import 'package:flutter/widgets.dart';
import 'package:media_kit/media_kit.dart';

import 'package:media_kit_video/src/video_controller/platform_video_controller.dart';

import 'package:media_kit_video/src/video_controller/native_video_controller/native_video_controller.dart';
import 'package:media_kit_video/src/video_controller/android_video_controller/android_video_controller.dart';
import 'package:media_kit_video/src/video_controller/web_video_controller/web_video_controller.dart';

/// {@template video_controller}
///
/// VideoController
/// ---------------
///
/// [VideoController] is used to initialize & display video output.
/// It takes reference to existing [Player] instance from `package:media_kit`.
///
/// Passing [VideoController] to [Video] widget will cause the video output to be displayed.
///
/// ```dart
/// late final player = Player();
/// late final controller = VideoController(player);
/// ```
///
/// **Configurable options:**
///
/// 1. You can limit size of the video output by specifying [VideoControllerConfiguration.width] & [VideoControllerConfiguration.height].
///    * A smaller width & height may yield substantial performance improvements.
///    * By default, both [VideoControllerConfiguration.height] & [VideoControllerConfiguration.width] are `null` i.e. output is based on video's resolution.
/// 2. You can reduce scale of the video output by specifying [VideoControllerConfiguration.scale].
///    * A smaller scale may yield substantial performance improvements. Specifying this value will cause [VideoControllerConfiguration.width] & [VideoControllerConfiguration.height] to be ignored.
///    * By default, [VideoControllerConfiguration.scale] is `1.0` i.e. output is based on video's resolution.
/// 3. You can switch between GPU & CPU rendering by specifying [VideoControllerConfiguration.enableHardwareAcceleration].
///    * Disabling the option may improve stability on certain devices.
///    * By default, [VideoControllerConfiguration.enableHardwareAcceleration] is `true` i.e. GPU (Direct3D/OpenGL/METAL) is utilized.
///
/// **Platform specific limitations & differences:**
///
/// **Android**
/// * [VideoControllerConfiguration.width] & [VideoControllerConfiguration.height] arguments have no effect.
///
/// **Web**
/// * [VideoControllerConfiguration.width] & [VideoControllerConfiguration.height] arguments have no effect.
/// * Only single [Video] output can be displayed for a [VideoController].
///   Displaying multiple [Video] widgets with same [VideoController] will cause only last mounted [Video] to be displayed.
/// * [VideoControllerConfiguration.enableHardwareAcceleration] is ignored i.e. GPU usage is dependent upon the web browser.
///
/// {@endtemplate}
class VideoController {
  /// The [Player] instance associated with this [VideoController].
  final Player player;

  /// Platform specific internal implementation initialized depending upon the current platform.
  final platform = Completer<PlatformVideoController>();

  /// Platform specific internal implementation initialized depending upon the current platform.
  final notifier = ValueNotifier<PlatformVideoController?>(null);

  /// Texture ID of the video output, registered with Flutter engine by the native implementation.
  final ValueNotifier<int?> id = ValueNotifier<int?>(null);

  /// [Rect] of the video output, received from the native implementation.
  final ValueNotifier<Rect?> rect = ValueNotifier<Rect?>(null);

  /// Linux only: whether the surface output carries HDR, as it settled against
  /// the compositor. Null while the video is on the texture.
  final ValueNotifier<bool?> surfaceHdr = ValueNotifier<bool?>(null);

  /// {@macro video_controller}
  VideoController(
    this.player, {
    VideoControllerConfiguration configuration =
        const VideoControllerConfiguration(),
  }) {
    player.platform?.isVideoControllerAttached = true;

    () async {
      final completer = Completer();
      WidgetsBinding.instance.addPostFrameCallback((_) => completer.complete());
      await completer.future;

      try {
        if (NativeVideoController.supported) {
          final result = await NativeVideoController.create(
            player,
            configuration,
          );
          platform.complete(result);
          notifier.value = result;
        } else if (AndroidVideoController.supported) {
          final result = await AndroidVideoController.create(
            player,
            configuration,
          );
          platform.complete(result);
          notifier.value = result;
        } else if (WebVideoController.supported) {
          final result = await WebVideoController.create(
            player,
            configuration,
          );
          platform.complete(result);
          notifier.value = result;
        }

        if (platform.isCompleted) {
          // Populate [id] & [rect] [ValueNotifier]s with the values from [platform] implementation of [PlatformVideoController].
          final controller = await platform.future;
          // Add listeners.
          void fn0() => id.value = controller.id.value;
          void fn1() => rect.value = controller.rect.value;
          fn0();
          fn1();
          controller.id.addListener(fn0);
          controller.rect.addListener(fn1);
          // Remove listeners upon [Player.dispose].
          player.platform?.release.add(() async {
            controller.id.removeListener(fn0);
            controller.rect.removeListener(fn1);
          });
          if (controller is NativeVideoController) {
            void fn2() => surfaceHdr.value = controller.surfaceHdr.value;
            controller.surfaceHdr.addListener(fn2);
            player.platform?.release.add(() async {
              controller.surfaceHdr.removeListener(fn2);
            });
          }
        } else {
          platform.completeError(
            UnimplementedError(
              '[VideoController] is unavailable for this platform.',
            ),
          );
        }
      } catch (exception, stacktrace) {
        platform.completeError(exception);
        debugPrint(exception.toString());
        debugPrint(stacktrace.toString());
      }

      if (!(player.platform?.videoControllerCompleter.isCompleted ?? true)) {
        player.platform?.videoControllerCompleter.complete();
      }
    }();
  }

  /// Sets the required size of the video output.
  /// This may yield substantial performance improvements if a small [width] & [height] is specified.
  ///
  /// Remember:
  /// * “Premature optimization is the root of all evil”
  /// * “With great power comes great responsibility”
  Future<void> setSize({
    int? width,
    int? height,
  }) async {
    final instance = await platform.future;
    return instance.setSize(
      width: width,
      height: height,
    );
  }

  /// A [Future] that completes when the first video frame has been rendered.
  Future<void> get waitUntilFirstFrameRendered async {
    final instance = await platform.future;
    return instance.waitUntilFirstFrameRendered;
  }

  /// Linux only: whether a surface output can be set up, i.e. the app runs on
  /// Wayland, the compositor has subsurfaces and the EGL driver makes contexts
  /// without a config. False elsewhere.
  static Future<bool> surfaceOutputSupported() =>
      NativeVideoController.surfaceOutputSupported();

  /// Linux only: whether the surface output can also carry HDR, i.e. the
  /// compositor takes PQ/BT.2020. Not whether the screen the window is on is
  /// in HDR mode: [surfaceHdr] says that once the surface output is on. False
  /// elsewhere.
  static Future<bool> surfaceOutputHdrSupported() =>
      NativeVideoController.surfaceOutputHdrSupported();

  /// Linux only: moves the video between Flutter's texture and a Wayland
  /// subsurface below the view, which can carry HDR ([surfaceHdr]). The view
  /// has to be see through where the video goes, and there is no texture
  /// while it's on. Needs [VideoControllerConfiguration.surfaceOutput].
  /// Answers once the target has a frame, or at once while the surface is
  /// hidden or has no geometry yet; false when the surface could not be set
  /// up, and the texture stays.
  Future<bool> setSurfaceOutput(bool enabled) async {
    final instance = await platform.future;
    if (instance is! NativeVideoController) return false;
    return instance.setSurfaceOutput(enabled);
  }

  /// Linux only: where the surface output goes, in physical pixels relative
  /// to the Flutter view. Can be set before or after the surface output is
  /// on; nothing is shown on the surface until it is.
  Future<void> setSurfaceGeometry(Rect rect) async {
    final instance = await platform.future;
    if (instance is! NativeVideoController) return;
    return instance.setSurfaceGeometry(rect);
  }

  /// Linux only: shows or hides the surface output, which keeps playing.
  Future<void> setSurfaceVisible(bool visible) async {
    final instance = await platform.future;
    if (instance is! NativeVideoController) return;
    return instance.setSurfaceVisible(visible);
  }

  /// Linux only: sets mpv's `target-*` options for the surface again, after
  /// the app (a user mpv.conf) overwrote them. Call it after setting
  /// `target-trc`, `target-prim`, `target-peak` or `dither-depth` while the
  /// surface output is on: the values set then are what the texture gets
  /// back when it goes off.
  Future<void> retargetSurface() async {
    final instance = await platform.future;
    if (instance is! NativeVideoController) return;
    return instance.retargetSurface();
  }
}
