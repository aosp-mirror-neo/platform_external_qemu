// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#pragma once

#include <grpcpp/grpcpp.h>

#include "android/emulation/control/virtual_scene_agent.h"
#include "emulator_controller.pb.h"

namespace android {
namespace emulation {
namespace control {

// Bridges EmulatorController AnimationState RPCs to QAndroidVirtualSceneAgent.
// Thread-safe; mAgent (if non-null) must outlive this instance.
class AnimationStateStream {
public:
    explicit AnimationStateStream(const QAndroidVirtualSceneAgent* agent);
    ~AnimationStateStream() = default;

    // Populates |reply| with the current animation state for |request->scene()|
    // (empty defaults to "environment").
    ::grpc::Status getAnimationState(const AnimationStateTarget* request,
                                     AnimationState* reply);

    // Applies any fields set on |request->state()| to |request->scene()| (empty
    // defaults to "environment"), leaving unset optional fields unchanged.
    ::grpc::Status setAnimationState(const SetAnimationStateRequest* request);

    // Returns a gRPC reactor (owned by the gRPC runtime and self-deleted in
    // OnDone) that emits the initial AnimationState immediately and streams
    // subsequent state/speed/position and playing-frame updates.
    ::grpc::ServerWriteReactor<AnimationState>* streamAnimationState(
            const AnimationStateTarget* request);

private:
    friend class AnimationStateStreamWriter;

    static AnimationState toProtoAnimationState(
            const VirtualSceneAnimationInfo& info);

    const QAndroidVirtualSceneAgent* mAgent;
};

}  // namespace control
}  // namespace emulation
}  // namespace android
