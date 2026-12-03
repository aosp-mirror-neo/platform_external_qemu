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
#include <condition_variable>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "android/emulation/control/virtual_scene_agent.h"
#include "android/virtualscene/AnimationInfoDispatcher.h"
#include "emulator_controller.grpc.pb.h"
#include "emulator_controller.pb.h"
#include "google/protobuf/empty.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace {

class NotifyingAnimationDispatcher {
public:
    uint64_t subscribe(uint64_t snapshotSeq,
                       const VirtualSceneAnimationInfo& snapshotInfo,
                       void* context,
                       AnimationInfoCallback callback) {
        const uint64_t id = mDispatcher.subscribe(snapshotSeq, snapshotInfo,
                                                  context, callback);
        mCv.notify_all();
        return id;
    }

    void unsubscribe(uint64_t subscriptionId) {
        mDispatcher.unsubscribe(subscriptionId);
        {
            std::lock_guard<std::mutex> guard(mWaitMutex);
        }
        mCv.notify_all();
    }

    void publish(uint64_t seq, const VirtualSceneAnimationInfo& info) {
        mDispatcher.publish(seq, info);
    }

    size_t subscriberCount() const { return mDispatcher.subscriberCount(); }

    bool waitForSubscriberCount(size_t expected,
                                std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> guard(mWaitMutex);
        return mCv.wait_for(guard, timeout, [this, expected]() {
            return mDispatcher.subscriberCount() == expected;
        });
    }

private:
    android::virtualscene::AnimationInfoDispatcher mDispatcher;
    std::mutex mWaitMutex;
    std::condition_variable mCv;
};

struct FakeVirtualSceneBackend {
    std::mutex lock;
    bool playing = true;
    float playbackSpeed = 1.0f;
    uint64_t playbackPositionUs = 0;
    uint64_t durationUs = 0;
    uint64_t seq = 0;
    std::function<void()> onAfterSubscribeSnapshotHook;
    NotifyingAnimationDispatcher dispatcher;

    static bool isEnvironment(const char* scene) {
        return !scene || scene[0] == '\0' ||
               std::strcmp(scene, VIRTUAL_SCENE_ENVIRONMENT_NAME) == 0;
    }

    VirtualSceneAnimationInfo snapshotLocked() const {
        VirtualSceneAnimationInfo info = {};
        info.scene = VIRTUAL_SCENE_ENVIRONMENT_NAME;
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

    uint64_t subscribeInfo(const char* scene,
                           void* context,
                           AnimationInfoCallback callback) {
        if (!callback || !isEnvironment(scene)) {
            return 0;
        }
        uint64_t snapshotSeq = 0;
        VirtualSceneAnimationInfo snapshotInfo = {};
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> guard(lock);
            snapshotSeq = ++seq;
            snapshotInfo = snapshotLocked();
            hook = std::move(onAfterSubscribeSnapshotHook);
        }
        if (hook) {
            hook();
        }
        return dispatcher.subscribe(snapshotSeq, snapshotInfo, context,
                                    callback);
    }

    void unsubscribeInfo(uint64_t subscriptionId) {
        dispatcher.unsubscribe(subscriptionId);
    }

    void initializeVideoScene(uint64_t videoDurationUs) {
        uint64_t nextSeq = 0;
        VirtualSceneAnimationInfo updated = {};
        {
            std::lock_guard<std::mutex> guard(lock);
            durationUs = videoDurationUs;
            playbackPositionUs = 0;
            playing = true;
            playbackSpeed = 1.0f;
            nextSeq = ++seq;
            updated = snapshotLocked();
        }
        dispatcher.publish(nextSeq, updated);
    }

    void uninitializeScene() {
        uint64_t nextSeq = 0;
        VirtualSceneAnimationInfo updated = {};
        {
            std::lock_guard<std::mutex> guard(lock);
            durationUs = 0;
            playbackPositionUs = 0;
            nextSeq = ++seq;
            updated = snapshotLocked();
        }
        dispatcher.publish(nextSeq, updated);
    }

    bool updateInfo(const char* scene,
                    const VirtualSceneAnimationUpdate* update) {
        if (!update || !isEnvironment(scene)) {
            return false;
        }
        uint64_t nextSeq = 0;
        VirtualSceneAnimationInfo updated = {};
        {
            std::lock_guard<std::mutex> guard(lock);
            if (update->hasState) {
                playing = (update->state ==
                           VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
            }
            if (update->hasPlaybackSpeed) {
                playbackSpeed = update->playbackSpeed;
            }
            if (update->hasPlaybackPositionUs) {
                playbackPositionUs = (durationUs > 0 &&
                                      update->playbackPositionUs > durationUs)
                                             ? durationUs
                                             : update->playbackPositionUs;
            }
            nextSeq = ++seq;
            updated = snapshotLocked();
        }
        dispatcher.publish(nextSeq, updated);
        return true;
    }

    std::pair<uint64_t, VirtualSceneAnimationInfo> snapshotFrameUpdate(
            uint64_t nextPositionUs) {
        std::lock_guard<std::mutex> guard(lock);
        playbackPositionUs = nextPositionUs;
        return {++seq, snapshotLocked()};
    }

    void advanceFrame(uint64_t nextPositionUs) {
        auto [nextSeq, updated] = snapshotFrameUpdate(nextPositionUs);
        dispatcher.publish(nextSeq, updated);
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
        .subscribeAnimationInfo =
                [](const char* scene,
                   void* context,
                   AnimationInfoCallback callback) -> uint64_t {
            return gBackend->subscribeInfo(scene, context, callback);
        },
        .unsubscribeAnimationInfo =
                [](uint64_t subscriptionId) {
                    gBackend->unsubscribeInfo(subscriptionId);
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
        if (mBackend) {
            EXPECT_EQ(mBackend->dispatcher.subscriberCount(), 0u);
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
        (void)unknownReader->Finish();
        EXPECT_TRUE(mBackend->dispatcher.waitForSubscriberCount(
                0u, std::chrono::seconds(5)));
    }

    mBackend->initializeVideoScene(10'000'000);

    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    AnimationStateTarget streamReq;
    streamReq.set_scene(VIRTUAL_SCENE_ENVIRONMENT_NAME);
    auto reader = mStub->streamAnimationState(&streamCtx, streamReq);

    // 1. Initial state emitted immediately on subscription.
    AnimationState evt;
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt.playback_position_ms(), 0u);
    EXPECT_EQ(evt.duration_ms(), 10000u);

    // Sub-millisecond position changes within the same rounded millisecond do
    // not emit duplicate protobuf messages.
    mBackend->advanceFrame(200);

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
    (void)reader->Finish();
    EXPECT_TRUE(mBackend->dispatcher.waitForSubscriberCount(
            0u, std::chrono::seconds(5)));
}

TEST_F(AnimationStateStreamTest, StreamsBootTransitionAndUninitializeReset) {
    // Subscribe while VirtualSceneManager is not yet initialized (durationUs ==
    // 0), matching a gRPC client connecting right after gRPC starts on boot.
    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    AnimationStateTarget streamReq;
    auto reader = mStub->streamAnimationState(&streamCtx, streamReq);

    AnimationState evt;
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_UNKNOWN);
    EXPECT_FALSE(evt.has_duration_ms());

    // Boot completes environment initialization with a pre-configured video.
    mBackend->initializeVideoScene(8'000'000);
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_FLOAT_EQ(evt.playback_speed(), 1.0f);
    EXPECT_EQ(evt.playback_position_ms(), 0u);
    EXPECT_EQ(evt.duration_ms(), 8000u);

    // Subsequent frame updates advance playback_position_ms.
    mBackend->advanceFrame(33'333);
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt.playback_position_ms(), 33u);
    EXPECT_EQ(evt.duration_ms(), 8000u);

    // Uninitializing the scene transitions subscribers back to STATE_UNKNOWN.
    mBackend->uninitializeScene();
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_UNKNOWN);
    EXPECT_FALSE(evt.has_duration_ms());

    streamCtx.TryCancel();
    (void)reader->Finish();
}

TEST_F(AnimationStateStreamTest,
       DeliversSingleInitialStateAndDropsOutOfOrderSnapshots) {
    // Simulate VirtualSceneManager::initialize() completing and publishing
    // STATE_PLAYING right after subscribeAnimationInfo() snapshots
    // STATE_UNKNOWN under mLock, before entering the dispatcher.
    mBackend->onAfterSubscribeSnapshotHook = [this]() {
        mBackend->initializeVideoScene(6'000'000);
    };

    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    AnimationStateTarget streamReq;
    auto reader = mStub->streamAnimationState(&streamCtx, streamReq);

    // Because initializeVideoScene() has a newer sequence number, the
    // subscriber receives STATE_PLAYING directly as its single initial message.
    AnimationState evt;
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_FLOAT_EQ(evt.playback_speed(), 1.0f);
    EXPECT_EQ(evt.playback_position_ms(), 0u);
    EXPECT_EQ(evt.duration_ms(), 6000u);

    // Capture a frame snapshot at 100ms on the update thread, then pause at
    // 250ms before the 100ms frame snapshot is published to the dispatcher.
    auto [staleSeq, staleInfo] = mBackend->snapshotFrameUpdate(100'000);
    {
        grpc::ClientContext setCtx;
        SetAnimationStateRequest setReq;
        setReq.mutable_state()->set_state(AnimationState::STATE_PAUSED);
        setReq.mutable_state()->set_playback_position_ms(250);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&setCtx, setReq, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PAUSED);
    EXPECT_EQ(evt.playback_position_ms(), 250u);

    // Delayed publication of the older 100ms playing snapshot must be ignored,
    // followed by a fresh resume update at 250ms.
    mBackend->dispatcher.publish(staleSeq, staleInfo);
    {
        grpc::ClientContext setCtx;
        SetAnimationStateRequest setReq;
        setReq.mutable_state()->set_state(AnimationState::STATE_PLAYING);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setAnimationState(&setCtx, setReq, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_EQ(evt.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt.playback_position_ms(), 250u);

    streamCtx.TryCancel();
    (void)reader->Finish();
}

TEST_F(AnimationStateStreamTest, MultipleConcurrentStreamsIsolateCancellation) {
    mBackend->initializeVideoScene(9'000'000);

    grpc::ClientContext ctx1;
    ctx1.set_deadline(std::chrono::system_clock::now() +
                      std::chrono::seconds(5));
    grpc::ClientContext ctx2;
    ctx2.set_deadline(std::chrono::system_clock::now() +
                      std::chrono::seconds(5));
    AnimationStateTarget req;
    auto reader1 = mStub->streamAnimationState(&ctx1, req);
    auto reader2 = mStub->streamAnimationState(&ctx2, req);

    AnimationState evt1;
    AnimationState evt2;
    ASSERT_TRUE(reader1->Read(&evt1));
    ASSERT_TRUE(reader2->Read(&evt2));
    EXPECT_EQ(evt1.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(evt2.state(), AnimationState::STATE_PLAYING);
    EXPECT_EQ(mBackend->dispatcher.subscriberCount(), 2u);

    // Cancelling client 1 unsubscribes only client 1; client 2 keeps streaming.
    ctx1.TryCancel();
    (void)reader1->Finish();
    EXPECT_TRUE(mBackend->dispatcher.waitForSubscriberCount(
            1u, std::chrono::seconds(5)));

    mBackend->advanceFrame(500'000);
    ASSERT_TRUE(reader2->Read(&evt2));
    EXPECT_EQ(evt2.playback_position_ms(), 500u);

    ctx2.TryCancel();
    (void)reader2->Finish();
    EXPECT_TRUE(mBackend->dispatcher.waitForSubscriberCount(
            0u, std::chrono::seconds(5)));
}

TEST(AnimationStateStreamAgentTest,
     ReturnsUnimplementedWhenSubscriptionMissingOrRejected) {
    auto testStreamStatus = [](const QAndroidVirtualSceneAgent* agent,
                               const std::string& scene) {
        AnimationStateStream stream(agent);
        TestAnimationStateService service(&stream);
        grpc::ServerBuilder builder;
        builder.RegisterService(&service);
        auto server = builder.BuildAndStart();
        EXPECT_NE(server, nullptr);

        auto stub = EmulatorController::NewStub(
                server->InProcessChannel(grpc::ChannelArguments()));
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(5));
        AnimationStateTarget req;
        req.set_scene(scene);
        auto reader = stub->streamAnimationState(&ctx, req);
        AnimationState msg;
        EXPECT_FALSE(reader->Read(&msg));
        grpc::Status status = reader->Finish();
        server->Shutdown();
        server->Wait();
        return status.error_code();
    };

    EXPECT_EQ(testStreamStatus(nullptr, ""), grpc::StatusCode::UNIMPLEMENTED);

    const QAndroidVirtualSceneAgent missingSubscribe = {
            .unsubscribeAnimationInfo = [](uint64_t) {},
    };
    EXPECT_EQ(testStreamStatus(&missingSubscribe, ""),
              grpc::StatusCode::UNIMPLEMENTED);

    const QAndroidVirtualSceneAgent missingUnsubscribe = {
            .subscribeAnimationInfo = [](const char*, void*,
                                         AnimationInfoCallback) -> uint64_t {
                return 0;
            },
    };
    EXPECT_EQ(testStreamStatus(&missingUnsubscribe, ""),
              grpc::StatusCode::UNIMPLEMENTED);

    const QAndroidVirtualSceneAgent stubReturningZero = {
            .subscribeAnimationInfo = [](const char*, void*,
                                         AnimationInfoCallback) -> uint64_t {
                return 0;
            },
            .unsubscribeAnimationInfo = [](uint64_t) {},
    };
    EXPECT_EQ(testStreamStatus(&stubReturningZero, ""),
              grpc::StatusCode::UNIMPLEMENTED);
    EXPECT_EQ(testStreamStatus(&stubReturningZero,
                               VIRTUAL_SCENE_ENVIRONMENT_NAME),
              grpc::StatusCode::UNIMPLEMENTED);
    EXPECT_EQ(testStreamStatus(&stubReturningZero, "nonexistent"),
              grpc::StatusCode::INVALID_ARGUMENT);
}

}  // namespace
}  // namespace control
}  // namespace emulation
}  // namespace android
