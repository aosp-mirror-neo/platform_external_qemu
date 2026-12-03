// Copyright (C) 2018 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "android/utils/compiler.h"

ANDROID_BEGIN_HEADER

#define VIRTUAL_SCENE_ENVIRONMENT_NAME "environment"

typedef enum VirtualSceneAnimationPlaybackState {
    VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN = 0,
    VIRTUAL_SCENE_ANIMATION_STATE_PAUSED = 1,
    VIRTUAL_SCENE_ANIMATION_STATE_PLAYING = 2,
} VirtualSceneAnimationPlaybackState;

typedef struct VirtualSceneAnimationInfo {
    const char* scene;
    VirtualSceneAnimationPlaybackState state;
    float playbackSpeed;
    uint64_t playbackPositionUs;
    uint64_t durationUs;
} VirtualSceneAnimationInfo;

typedef struct VirtualSceneAnimationUpdate {
    bool hasState;
    VirtualSceneAnimationPlaybackState state;
    bool hasPlaybackSpeed;
    float playbackSpeed;
    bool hasPlaybackPositionUs;
    uint64_t playbackPositionUs;
} VirtualSceneAnimationUpdate;

// Callback called to enumerate posters and their current values in the scene.
//
// |posterName| - Name of the poster position, such as "wall" or "table".
// |minWidth| - The poster position's minimum width, in meters.
// |maxWidth| - The poster position's maximum width, in meters.
// |filename| - Path to an image file, either PNG or JPEG, or nullptr if none
//              is set.
// |scale| - The poster scale, a value between 0 and 1.
typedef void (*EnumeratePostersCallback)(void* context,
                                         const char* posterName,
                                         float minWidth,
                                         float maxWidth,
                                         const char* filename,
                                         float scale);

// Callback called to enumerate webcams available on the host.
typedef void (*EnumerateWebcamsCallback)(void* context,
                                         const char* userFacingName,
                                         const char* label,
                                         const char* id);

// Callback called to return key/value pairs.
typedef void (*KeyValueCallback)(void* context,
                                 const char* key,
                                 const char* value);

// Callback invoked synchronously with the current animation state on
// subscription and on each subsequent animation state or frame update.
//
// |info| is valid only for the duration of the callback invocation; callers
// must copy it by value if retaining it. Callbacks run synchronously under the
// subscription lock and must be non-blocking; implementations must not call any
// QAndroidVirtualSceneAgent subscription or state-mutating method re-entrantly
// from within this callback.
typedef void (*AnimationInfoCallback)(void* context,
                                      const VirtualSceneAnimationInfo* info);

typedef struct QAndroidVirtualSceneAgent {
    // Set the initial poster of the scene, loaded from persisted settings.
    // Command line flags take precedence, so if the -virtualscene-poster flag
    // has been specified for the posterName this call will not replace it.
    //
    // |posterName| - Name of the poster position, such as "wall" or "table".
    // |filename| - Path to an image file, either PNG or JPEG, or nullptr
    //              to set to default.
    void (*setInitialPoster)(const char* posterName, const char* filename);

    // Load a poster into the scene from a file.
    //
    // |posterName| - Name of the poster position, such as "wall" or "table".
    // |filename| - Path to an image file, either PNG or JPEG, or nullptr
    //              to set to default.
    //
    // Returns true if the poster name was valid and the image will be loaded.
    bool (*loadPoster)(const char* posterName, const char* filename);

    // Enumerate posters in the scene and their current values.  Synchronously
    // calls the callback for each poster in the scene.
    //
    // |context| - Context object, passed into callback.
    // |callback| - Callback to be invoked for each poster.
    void (*enumeratePosters)(void* context, EnumeratePostersCallback callback);

    // Set the scale of a poster.
    //
    // |posterName| - Name of the poster position, such as "wall" or "table".
    // |scale| - Poster scale, a value between 0 and 1. The value will be
    //          clamped between the poster's minimum size and 1.
    void (*setPosterScale)(const char* posterName, float scale);

    // Enable/Disable the TV animation.
    //
    // |state| - State of the TV animation. True to enable TV animation, false
    // to disable.
    void (*setAnimationState)(bool state);

    // Get the TV animation state.
    //
    // Returns true for enabled, false for disabled.
    bool (*getAnimationState)();

    // Reloads the environment, the scene and the settings.
    //
    // |environmentData| - String data for environment.ini file. If invalid,
    // AVD's file will be used.
    // Returns true on success, false for failure.
    bool (*reloadEnvironment)(const char* environmentData);

    // Get the environment key/value pairs.
    void (*getEnvironment)(void* context, KeyValueCallback callback);

    // Returns a pointer to the event listener that can be used to track changes
    // to the animation state.
    void* (*getAnimationStateEventListener)();

    // Enumerate webcams available on the host. Synchronously calls the callback
    // for each webcam.
    void (*enumerateWebcams)(void* context, EnumerateWebcamsCallback callback);

    // Get the animation playback info for a named scene (nullptr or "" defaults
    // to "environment"). Returns false if the scene name is unknown.
    bool (*getAnimationInfo)(const char* scene,
                             VirtualSceneAnimationInfo* outInfo);

    // Atomically update animation playback settings for a named scene (nullptr
    // or "" defaults to "environment"). Returns false if the scene name or
    // update values are invalid.
    bool (*updateAnimationInfo)(const char* scene,
                                const VirtualSceneAnimationUpdate* update);

    // Subscribe to animation playback info for a named scene (nullptr or ""
    // defaults to VIRTUAL_SCENE_ENVIRONMENT_NAME). Thread-safe. Atomically
    // registers the subscriber and synchronously invokes |callback| once with
    // the current animation info before returning a non-zero subscription ID.
    // Returns 0 without invoking |callback| if |scene| is unknown or |callback|
    // is null.
    uint64_t (*subscribeAnimationInfo)(const char* scene,
                                       void* context,
                                       AnimationInfoCallback callback);

    // Unsubscribe a previously registered animation info callback. Thread-safe
    // and idempotent on 0 or unknown/already-removed IDs. Once this call
    // returns, |callback| will not be invoked again. Must not be called
    // re-entrantly from within |callback|.
    void (*unsubscribeAnimationInfo)(uint64_t subscriptionId);

    // Reloads the environment, the scene and the settings, atomically applying
    // |initialAnimation| (if non-null) before updating the scene or notifying
    // animation listeners.
    bool (*reloadEnvironmentWithAnimationState)(
            const char* environmentData,
            const VirtualSceneAnimationUpdate* initialAnimation);
} QAndroidVirtualSceneAgent;

ANDROID_END_HEADER
