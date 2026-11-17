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
#include "android/emulation/control/camera/AnimationStateStream.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "aemu/base/EventNotificationSupport.h"
#include "android/emulation/control/utils/EventSupport.h"

namespace android {
namespace emulation {
namespace control {
namespace {

using Publisher =
        android::base::EventNotificationSupport<VirtualSceneAnimationInfo>;
using Listener =
        android::base::RaiiEventListener<Publisher, VirtualSceneAnimationInfo>;

constexpr uint64_t usToMsRounded(uint64_t us) {
    return (us > UINT64_MAX - 500) ? (UINT64_MAX / 1000) : ((us + 500) / 1000);
}

class ErrorAnimationStateWriteReactor
    : public ::grpc::ServerWriteReactor<AnimationState> {
public:
    explicit ErrorAnimationStateWriteReactor(const ::grpc::Status& status) {
        Finish(status);
    }

    void OnDone() override { delete this; }
};

}  // namespace

class AnimationStateStreamWriter : public SimpleServerWriter<AnimationState> {
public:
    AnimationStateStreamWriter(const QAndroidVirtualSceneAgent* agent,
                               std::string scene,
                               const AnimationState& initialState)
        : mScene(std::move(scene)), mLastState(initialState) {
        Write(mLastState);
        if (agent && agent->getAnimationInfoEventListener) {
            auto* publisher = static_cast<Publisher*>(
                    agent->getAnimationInfoEventListener());
            if (publisher) {
                mListener = std::make_unique<Listener>(
                        publisher,
                        [this](const VirtualSceneAnimationInfo info) {
                            onEvent(info);
                        });
            }
        }
    }

    ~AnimationStateStreamWriter() override { mListener.reset(); }

    void OnCancel() override {
        mListener.reset();
        Finish(::grpc::Status::CANCELLED);
    }

    void OnDone() override {
        CloseWriter();
        mListener.reset();
        delete this;
    }

private:
    void onEvent(const VirtualSceneAnimationInfo& info) {
        const char* eventScene = (info.scene && info.scene[0] != '\0')
                                         ? info.scene
                                         : "environment";
        if (mScene != eventScene) {
            return;
        }
        const AnimationState nextState =
                AnimationStateStream::toProtoAnimationState(info);
        const std::lock_guard<std::mutex> lock(mEventLock);
        if (!google::protobuf::util::MessageDifferencer::Equals(nextState,
                                                                mLastState)) {
            mLastState = nextState;
            Write(nextState);
        }
    }

    std::string mScene;
    std::mutex mEventLock;
    AnimationState mLastState;
    std::unique_ptr<Listener> mListener;
};

AnimationStateStream::AnimationStateStream(
        const QAndroidVirtualSceneAgent* agent)
    : mAgent(agent) {}

AnimationState AnimationStateStream::toProtoAnimationState(
        const VirtualSceneAnimationInfo& info) {
    AnimationState proto;
    if (info.state == VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN ||
        info.durationUs == 0) {
        proto.set_state(AnimationState::STATE_UNKNOWN);
        return proto;
    }

    proto.set_state(info.state == VIRTUAL_SCENE_ANIMATION_STATE_PLAYING
                            ? AnimationState::STATE_PLAYING
                            : AnimationState::STATE_PAUSED);
    proto.set_playback_speed(info.playbackSpeed);
    proto.set_playback_position_ms(usToMsRounded(info.playbackPositionUs));
    proto.set_duration_ms(usToMsRounded(info.durationUs));
    return proto;
}

::grpc::Status AnimationStateStream::getAnimationState(
        const AnimationStateTarget* request,
        AnimationState* reply) {
    if (!mAgent || !mAgent->getAnimationInfo) {
        return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                              "getAnimationState not supported by this agent");
    }
    VirtualSceneAnimationInfo info = {};
    if (!mAgent->getAnimationInfo(request->scene().c_str(), &info)) {
        return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                              "Unknown scene: " + request->scene());
    }
    *reply = toProtoAnimationState(info);
    return ::grpc::Status::OK;
}

::grpc::Status AnimationStateStream::setAnimationState(
        const SetAnimationStateRequest* request) {
    if (!mAgent || !mAgent->updateAnimationInfo) {
        return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                              "setAnimationState not supported by this agent");
    }

    const AnimationState& animState = request->state();
    VirtualSceneAnimationUpdate update = {};
    if (animState.has_state()) {
        switch (animState.state()) {
            case AnimationState::STATE_PAUSED:
                update.hasState = true;
                update.state = VIRTUAL_SCENE_ANIMATION_STATE_PAUSED;
                break;
            case AnimationState::STATE_PLAYING:
                update.hasState = true;
                update.state = VIRTUAL_SCENE_ANIMATION_STATE_PLAYING;
                break;
            default:
                return ::grpc::Status(
                        ::grpc::StatusCode::INVALID_ARGUMENT,
                        "Invalid animation state " +
                                AnimationState::State_Name(animState.state()) +
                                "; expected STATE_PAUSED or STATE_PLAYING");
        }
    }

    if (animState.has_playback_speed()) {
        float speed = animState.playback_speed();
        if (!std::isfinite(speed)) {
            return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                                  "playback_speed must be finite, got: " +
                                          std::to_string(speed));
        }
        update.hasPlaybackSpeed = true;
        update.playbackSpeed = (speed == 0.0f) ? 0.0f : speed;
    }

    if (animState.has_playback_position_ms()) {
        uint64_t ms = animState.playback_position_ms();
        update.hasPlaybackPositionUs = true;
        update.playbackPositionUs =
                (ms > UINT64_MAX / 1000) ? UINT64_MAX : (ms * 1000);
    }

    if (!mAgent->updateAnimationInfo(request->scene().c_str(), &update)) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                "Unknown scene or invalid animation state update for scene: " +
                        request->scene());
    }
    return ::grpc::Status::OK;
}

::grpc::ServerWriteReactor<AnimationState>*
AnimationStateStream::streamAnimationState(
        const AnimationStateTarget* request) {
    if (!mAgent || !mAgent->getAnimationInfo) {
        return new ErrorAnimationStateWriteReactor(::grpc::Status(
                ::grpc::StatusCode::UNIMPLEMENTED,
                "streamAnimationState not supported by this agent"));
    }

    VirtualSceneAnimationInfo info = {};
    if (!mAgent->getAnimationInfo(request->scene().c_str(), &info)) {
        return new ErrorAnimationStateWriteReactor(
                ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                               "Unknown scene: " + request->scene()));
    }

    std::string targetScene =
            request->scene().empty() ? "environment" : request->scene();
    return new AnimationStateStreamWriter(mAgent, std::move(targetScene),
                                          toProtoAnimationState(info));
}

}  // namespace control
}  // namespace emulation
}  // namespace android
