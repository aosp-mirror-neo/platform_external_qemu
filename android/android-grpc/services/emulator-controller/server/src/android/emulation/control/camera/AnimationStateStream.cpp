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

#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>

#include "android/grpc/utils/SimpleAsyncGrpc.h"
#include "google/protobuf/util/message_differencer.h"

namespace android {
namespace emulation {
namespace control {
namespace {

constexpr uint64_t usToMsRounded(uint64_t us) {
    return (us > UINT64_MAX - 500) ? (UINT64_MAX / 1000) : ((us + 500) / 1000);
}

bool isKnownAnimationScene(const std::string& scene) {
    return scene.empty() || scene == VIRTUAL_SCENE_ENVIRONMENT_NAME;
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
    explicit AnimationStateStreamWriter(const QAndroidVirtualSceneAgent* agent)
        : mAgent(agent) {}

    ~AnimationStateStreamWriter() override { unsubscribe(); }

    bool start(const char* scene) {
        if (!mAgent || !mAgent->subscribeAnimationInfo ||
            !mAgent->unsubscribeAnimationInfo) {
            return false;
        }
        const uint64_t id = mAgent->subscribeAnimationInfo(
                scene, this,
                &AnimationStateStreamWriter::onAnimationInfoCallback);
        if (id == 0) {
            return false;
        }
        mSubscriptionId.store(id, std::memory_order_release);
        return true;
    }

    void OnCancel() override {
        unsubscribe();
        CloseWriter();
        Finish(::grpc::Status::CANCELLED);
    }

    void OnDone() override {
        unsubscribe();
        CloseWriter();
        delete this;
    }

private:
    static void onAnimationInfoCallback(void* context,
                                        const VirtualSceneAnimationInfo* info) {
        if (!context || !info) {
            return;
        }
        static_cast<AnimationStateStreamWriter*>(context)->onAnimationInfo(
                *info);
    }

    void onAnimationInfo(const VirtualSceneAnimationInfo& info) {
        const AnimationState nextState =
                AnimationStateStream::toProtoAnimationState(info);
        const std::lock_guard<std::mutex> lock(mStateLock);
        if (!mHasEmitted || !google::protobuf::util::MessageDifferencer::Equals(
                                    nextState, mLastState)) {
            mHasEmitted = true;
            mLastState = nextState;
            Write(nextState);
        }
    }

    void unsubscribe() {
        const uint64_t id =
                mSubscriptionId.exchange(0, std::memory_order_acq_rel);
        if (id != 0 && mAgent && mAgent->unsubscribeAnimationInfo) {
            mAgent->unsubscribeAnimationInfo(id);
        }
    }

    const QAndroidVirtualSceneAgent* mAgent = nullptr;
    std::atomic<uint64_t> mSubscriptionId{0};
    std::mutex mStateLock;
    bool mHasEmitted = false;
    AnimationState mLastState;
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
    if (!mAgent || !mAgent->subscribeAnimationInfo ||
        !mAgent->unsubscribeAnimationInfo) {
        return new ErrorAnimationStateWriteReactor(::grpc::Status(
                ::grpc::StatusCode::UNIMPLEMENTED,
                "Failed to start animation state stream: "
                "QAndroidVirtualSceneAgent animation subscription is not "
                "implemented; verify virtual scene support is enabled."));
    }

    auto* writer = new AnimationStateStreamWriter(mAgent);
    if (!writer->start(request->scene().c_str())) {
        delete writer;
        if (isKnownAnimationScene(request->scene())) {
            return new ErrorAnimationStateWriteReactor(::grpc::Status(
                    ::grpc::StatusCode::UNIMPLEMENTED,
                    "Failed to start animation state stream for scene '" +
                            request->scene() +
                            "': agent rejected animation subscription; verify "
                            "virtual scene streaming is supported."));
        }
        return new ErrorAnimationStateWriteReactor(::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                "Failed to start animation state stream for scene '" +
                        request->scene() +
                        "': unknown scene; specify \"\" or \"" VIRTUAL_SCENE_ENVIRONMENT_NAME
                        "\"."));
    }
    return writer;
}

}  // namespace control
}  // namespace emulation
}  // namespace android
