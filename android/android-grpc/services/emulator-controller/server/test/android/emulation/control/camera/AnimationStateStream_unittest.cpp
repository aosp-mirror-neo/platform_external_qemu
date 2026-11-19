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

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

#include "aemu/base/EventNotificationSupport.h"
#include "android/emulation/control/virtual_scene_agent.h"
#include "emulator_controller.grpc.pb.h"
#include "emulator_controller.pb.h"
#include "google/protobuf/empty.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace {

class FakeAnimationPublisher : public android::base::EventNotificationSupport<
                                       VirtualSceneAnimationInfo> {
public:
    void publish(const VirtualSceneAnimationInfo& info) { fireEvent(info); }
};

struct FakeVirtualSceneBackend {
    std::mutex lock;
    bool playing = true;
    float playbackSpeed = 1.0f;
    uint64_t playbackPositionUs = 0;
    uint64_t durationUs = 0;
    FakeAnimationPublisher publisher;

    static bool isEnvironment(const char* scene) {
        return !scene || scene[0] == '\0' ||
               std::strcmp(scene, "environment") == 0;
    }

    VirtualSceneAnimationInfo snapshotLocked() const {
        VirtualSceneAnimationInfo info = {};
        info.scene = "environment";
        if (durationUs == 0) {
            info.state = VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN;
            return info;
        }
        info.state = playing ? VIRTUAL_SCENE_ANIMATION_STATE_PLAYING
                             : VIRTUAL_SCENE_ANIMATION_STATE_PAUSED;
        info.playbackSpeed = playbackSpeed;
        info.playbackPositionUs = playbackPositionUs;
        info.durationUs = durationUs;
        return info;
    }

    bool getInfo(const char* scene, VirtualSceneAnimationInfo* outInfo) {
        if (!outInfo || !isEnvironment(scene)) {
            return false;
        }
        std::lock_guard<std::mutex> guard(lock);
        *outInfo = snapshotLocked();
        return true;
    }

    bool updateInfo(const char* scene,
                    const VirtualSceneAnimationUpdate* update) {
        if (!update || !isEnvironment(scene)) {
            return false;
        }
        VirtualSceneAnimationInfo updated = {};
        bool changed = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (update->hasState) {
                bool nextPlaying = (update->state ==
                                    VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
                if (playing != nextPlaying) {
                    playing = nextPlaying;
                    changed = true;
                }
            }
            if (update->hasPlaybackSpeed) {
                if (playbackSpeed != update->playbackSpeed) {
                    playbackSpeed = update->playbackSpeed;
                    changed = true;
                }
            }
            if (update->hasPlaybackPositionUs) {
                uint64_t clamped = (durationUs > 0 &&
                                    update->playbackPositionUs > durationUs)
                                           ? durationUs
                                           : update->playbackPositionUs;
                if (playbackPositionUs != clamped) {
                    playbackPositionUs = clamped;
                    changed = true;
                }
            }
            updated = snapshotLocked();
        }
        if (changed) {
            publisher.publish(updated);
        }
        return true;
    }

    void advanceFrame(uint64_t nextPositionUs) {
        VirtualSceneAnimationInfo updated = {};
        {
            std::lock_guard<std::mutex> guard(lock);
            playbackPositionUs = nextPositionUs;
            updated = snapshotLocked();
        }
        publisher.publish(updated);
    }
};

FakeVirtualSceneBackend* gBackend = nullptr;

const QAndroidVirtualSceneAgent kFakeVirtualSceneAgent = {
        .getAnimationInfo = [](const char* scene,
                               VirtualSceneAnimationInfo* outInfo) -> bool {
            return gBackend->getInfo(scene, outInfo);
        },
        .updateAnimationInfo = [](const char* scene,
                                  const VirtualSceneAnimationUpdate* update)
                -> bool { return gBackend->updateInfo(scene, update); },
        .getAnimationInfoEventListener = []() -> void* {
            return &gBackend->publisher;
        },
};

class TestAnimationStateService final
    : public EmulatorController::WithCallbackMethod_streamAnimationState<
              EmulatorController::Service> {
public:
    explicit TestAnimationStateService(AnimationStateStream* stream)
        : mStream(stream) {}

    ::grpc::Status getAnimationState(::grpc::ServerContext* /*context*/,
                                     const AnimationStateTarget* request,
                                     AnimationState* reply) override {
        return mStream->getAnimationState(request, reply);
    }

    ::grpc::Status setAnimationState(
            ::grpc::ServerContext* /*context*/,
            const SetAnimationStateRequest* request,
            ::google::protobuf::Empty* /*reply*/) override {
        return mStream->setAnimationState(request);
    }

    ::grpc::ServerWriteReactor<AnimationState>* streamAnimationState(
            ::grpc::CallbackServerContext* /*context*/,
            const AnimationStateTarget* request) override {
        return mStream->streamAnimationState(request);
    }

private:
    AnimationStateStream* mStream;
};

class AnimationStateStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        mBackend = std::make_unique<FakeVirtualSceneBackend>();
        gBackend = mBackend.get();
        mStream =
                std::make_unique<AnimationStateStream>(&kFakeVirtualSceneAgent);
        mService = std::make_unique<TestAnimationStateService>(mStream.get());

        grpc::ServerBuilder builder;
        builder.RegisterService(mService.get());
        mServer = builder.BuildAndStart();
        ASSERT_NE(mServer, nullptr);

        auto channel = mServer->InProcessChannel(grpc::ChannelArguments());
        mStub = EmulatorController::NewStub(channel);
    }

    void TearDown() override {
        if (mServer) {
            mServer->Shutdown();
            mServer->Wait();
        }
        mService.reset();
        mStream.reset();
        gBackend = nullptr;
        mBackend.reset();
    }

    std::unique_ptr<FakeVirtualSceneBackend> mBackend;
    std::unique_ptr<AnimationStateStream> mStream;
    std::unique_ptr<TestAnimationStateService> mService;
    std::unique_ptr<grpc::Server> mServer;
    std::unique_ptr<EmulatorController::Stub> mStub;
};

TEST_F(AnimationStateStreamTest, GetAndSetPartialUpdatesWithRounding) {
    // When durationUs == 0, reports STATE_UNKNOWN and defaults empty target
    // scene to "environment".
    {
        grpc::ClientContext ctx;
        AnimationStateTarget req;
        AnimationState reply;
        ASSERT_TRUE(mStub->getAnimationState(&ctx, req, &reply).ok());
        EXPECT_EQ(reply.state(), AnimationState::STATE_UNKNOWN);
        EXPECT_FALSE(reply.has_duration_ms());
    }

    // Configure a 10,000.6 ms video at 1,234.5 ms.
    mBackend->durationUs = 10'000'600;
    mBackend->playbackPositionUs = 1'234'500;
    mBackend->playing = true;
    mBackend->playbackSpeed = 1.0f;

    {
        grpc::ClientContext ctx;
        AnimationStateTarget req;
        AnimationState reply;
        ASSERT_TRUE(mStub->getAnimationState(&ctx, req, &reply).ok());
        EXPECT_EQ(reply.state(), AnimationState::STATE_PLAYING);
        EXPECT_FLOAT_EQ(reply.playback_speed(), 1.0f);
        EXPECT_EQ(reply.playback_position_ms(), 1235u);
        EXPECT_EQ(reply.duration_ms(), 10001u);
    }

    // Pause without changing position or speed.
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_state(AnimationState::STATE_PAUSED);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&ctx, req, &empty).ok());
    }
    EXPECT_FALSE(mBackend->playing);
    EXPECT_EQ(mBackend->playbackPositionUs, 1'234'500u);
    EXPECT_FLOAT_EQ(mBackend->playbackSpeed, 1.0f);

    // Seek and change speed without changing paused state.
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.set_scene("environment");
        req.mutable_state()->set_playback_position_ms(5000);
        req.mutable_state()->set_playback_speed(2.0f);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&ctx, req, &empty).ok());
    }
    EXPECT_FALSE(mBackend->playing);
    EXPECT_EQ(mBackend->playbackPositionUs, 5'000'000u);
    EXPECT_FLOAT_EQ(mBackend->playbackSpeed, 2.0f);

    // Negative and zero playback speeds are accepted and round-trip cleanly.
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_playback_speed(-1.5f);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&ctx, req, &empty).ok());
    }
    EXPECT_FLOAT_EQ(mBackend->playbackSpeed, -1.5f);
    {
        grpc::ClientContext ctx;
        AnimationStateTarget req;
        AnimationState reply;
        ASSERT_TRUE(mStub->getAnimationState(&ctx, req, &reply).ok());
        EXPECT_FLOAT_EQ(reply.playback_speed(), -1.5f);
    }
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_playback_speed(0.0f);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&ctx, req, &empty).ok());
    }
    EXPECT_FLOAT_EQ(mBackend->playbackSpeed, 0.0f);
}

TEST_F(AnimationStateStreamTest, ValidationRejectsInvalidArguments) {
    mBackend->durationUs = 5'000'000;

    // Unknown scene rejected by get and set.
    {
        grpc::ClientContext ctx;
        AnimationStateTarget req;
        req.set_scene("nonexistent");
        AnimationState reply;
        auto status = mStub->getAnimationState(&ctx, req, &reply);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.set_scene("nonexistent");
        req.mutable_state()->set_state(AnimationState::STATE_PLAYING);
        google::protobuf::Empty empty;
        auto status = mStub->setAnimationState(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // Setting STATE_UNKNOWN or non-finite speed rejected.
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_state(AnimationState::STATE_UNKNOWN);
        google::protobuf::Empty empty;
        auto status = mStub->setAnimationState(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_playback_speed(
                std::numeric_limits<float>::infinity());
        google::protobuf::Empty empty;
        auto status = mStub->setAnimationState(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_playback_speed(
                -std::numeric_limits<float>::infinity());
        google::protobuf::Empty empty;
        auto status = mStub->setAnimationState(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }
    {
        grpc::ClientContext ctx;
        SetAnimationStateRequest req;
        req.mutable_state()->set_playback_speed(
                std::numeric_limits<float>::quiet_NaN());
        google::protobuf::Empty empty;
        auto status = mStub->setAnimationState(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // Streaming an unknown scene immediately finishes with INVALID_ARGUMENT.
    {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(5));
        AnimationStateTarget req;
        req.set_scene("nonexistent");
        auto reader = mStub->streamAnimationState(&ctx, req);
        AnimationState msg;
        EXPECT_FALSE(reader->Read(&msg));
        auto status = reader->Finish();
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }
}

TEST_F(AnimationStateStreamTest, StreamsInitialStateChangesAndPlayingFrames) {
    // 0. Initial subscription while durationUs == 0 emits STATE_UNKNOWN.
    {
        grpc::ClientContext unknownCtx;
        unknownCtx.set_deadline(std::chrono::system_clock::now() +
                                std::chrono::seconds(5));
        AnimationStateTarget unknownReq;
        auto unknownReader =
                mStub->streamAnimationState(&unknownCtx, unknownReq);
        AnimationState unknownEvt;
        ASSERT_TRUE(unknownReader->Read(&unknownEvt));
        EXPECT_EQ(unknownEvt.state(), AnimationState::STATE_UNKNOWN);
        EXPECT_FALSE(unknownEvt.has_duration_ms());
        unknownCtx.TryCancel();
    }

    mBackend->durationUs = 10'000'000;
    mBackend->playbackPositionUs = 0;
    mBackend->playing = true;
    mBackend->playbackSpeed = 1.0f;

    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    AnimationStateTarget streamReq;
    auto reader = mStub->streamAnimationState(&streamCtx, streamReq);

    // 1. Initial state emitted immediately on subscription.
    AnimationState evt;
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt.playback_position_ms(), 0u);
    EXPECT_EQ(evt.duration_ms(), 10000u);

    // Events for unrelated scenes are filtered out.
    VirtualSceneAnimationInfo otherSceneEvt = {};
    otherSceneEvt.scene = "other_scene";
    otherSceneEvt.state = VIRTUAL_SCENE_ANIMATION_STATE_PAUSED;
    otherSceneEvt.playbackSpeed = 2.0f;
    otherSceneEvt.playbackPositionUs = 999'000;
    otherSceneEvt.durationUs = 10'000'000;
    mBackend->publisher.publish(otherSceneEvt);

    // 2. Frame updates emitted while playing.
    mBackend->advanceFrame(33'333);
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt.playback_position_ms(), 33u);

    mBackend->advanceFrame(66'666);
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.playback_position_ms(), 67u);

    // 3. State + seek update via setAnimationState emitted as single atomic
    // update.
    {
        grpc::ClientContext setCtx;
        SetAnimationStateRequest setReq;
        setReq.mutable_state()->set_state(AnimationState::STATE_PAUSED);
        setReq.mutable_state()->set_playback_position_ms(2500);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&setCtx, setReq, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PAUSED);
    EXPECT_EQ(evt.playback_position_ms(), 2500u);

    streamCtx.TryCancel();
}

}  // namespace
}  // namespace control
}  // namespace emulation
}  // namespace android
