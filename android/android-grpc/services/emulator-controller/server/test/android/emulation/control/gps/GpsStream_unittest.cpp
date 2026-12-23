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

#include "android/emulation/control/gps/GpsStream.h"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "android/emulation/control/location_agent.h"
#include "android/gps.h"
#include "emulator_controller.grpc.pb.h"
#include "emulator_controller.pb.h"
#include "google/protobuf/empty.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace {

// Single-threaded FIFO task queue mimicking QEMU's main looper, with optional
// pause/resume control so tests can prove `setGps` is non-blocking.
class FakeMainLooper {
public:
    FakeMainLooper() : mThread([this]() { run(); }) {}

    ~FakeMainLooper() { stop(); }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mStopped) {
                return;
            }
            mStopped = true;
            mPaused = false;
        }
        mCv.notify_all();
        if (mThread.joinable()) {
            mThread.join();
        }
    }

    void pause() {
        std::lock_guard<std::mutex> lock(mLock);
        mPaused = true;
    }

    void resume() {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mPaused = false;
        }
        mCv.notify_all();
    }

    void runAsync(GpsStream::Task task) {
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mStopped) {
                return;
            }
            mQueue.push_back(std::move(task));
        }
        mCv.notify_all();
    }

    void runSync(GpsStream::Task task) {
        std::mutex doneLock;
        std::condition_variable doneCv;
        bool done = false;
        runAsync([&]() {
            task();
            {
                std::lock_guard<std::mutex> lock(doneLock);
                done = true;
            }
            doneCv.notify_all();
        });
        std::unique_lock<std::mutex> lock(doneLock);
        doneCv.wait(lock, [&]() { return done; });
    }

    size_t pendingCount() const {
        std::lock_guard<std::mutex> lock(mLock);
        return mQueue.size();
    }

private:
    void run() {
        while (true) {
            GpsStream::Task task;
            {
                std::unique_lock<std::mutex> lock(mLock);
                mCv.wait(lock, [this]() {
                    return mStopped || (!mPaused && !mQueue.empty());
                });
                if (mStopped && mQueue.empty()) {
                    return;
                }
                if (mPaused || mQueue.empty()) {
                    continue;
                }
                task = std::move(mQueue.front());
                mQueue.pop_front();
            }
            task();
        }
    }

    mutable std::mutex mLock;
    std::condition_variable mCv;
    std::deque<GpsStream::Task> mQueue;
    bool mPaused = false;
    bool mStopped = false;
    std::thread mThread;
};

struct FakeLocationBackend {
    std::mutex lock;
    double latitude = 37.422;
    double longitude = -122.084;
    double elevation = 10.0;
    double speedKnots = 0.0;
    double heading = 0.0;
    int satellites = 8;
    bool passiveUpdate = true;
    bool signalEnabled = true;
    int64_t lastTimeSec = 0;
    int64_t lastTimeUsec = 0;
    int sendLocCalls = 0;
};

FakeLocationBackend* gBackend = nullptr;

QAndroidLocationAgent makeFakeLocationAgent() {
    QAndroidLocationAgent agent{};
    agent.gpsIsSupported = []() -> bool { return true; };
    agent.gpsSendLoc = [](double lat, double lon, double elev, double speed,
                          double heading, int nSat, const struct timeval* tv) {
        std::lock_guard<std::mutex> guard(gBackend->lock);
        gBackend->latitude = lat;
        gBackend->longitude = lon;
        gBackend->elevation = elev;
        gBackend->speedKnots = speed;
        gBackend->heading = heading;
        gBackend->satellites = nSat;
        if (tv) {
            gBackend->lastTimeSec = tv->tv_sec;
            gBackend->lastTimeUsec = tv->tv_usec;
        }
        ++gBackend->sendLocCalls;
    };
    agent.gpsGetLoc = [](double* outLat, double* outLon, double* outElev,
                         double* outSpeed, double* outHeading,
                         int* outSat) -> int {
        std::lock_guard<std::mutex> guard(gBackend->lock);
        if (outLat)
            *outLat = gBackend->latitude;
        if (outLon)
            *outLon = gBackend->longitude;
        if (outElev)
            *outElev = gBackend->elevation;
        if (outSpeed)
            *outSpeed = gBackend->speedKnots;
        if (outHeading)
            *outHeading = gBackend->heading;
        if (outSat)
            *outSat = gBackend->satellites;
        return 0;
    };
    agent.gpsGetPassiveUpdate = []() -> bool {
        std::lock_guard<std::mutex> guard(gBackend->lock);
        return gBackend->passiveUpdate;
    };
    agent.gpsGetGpsSignal = []() -> bool {
        std::lock_guard<std::mutex> guard(gBackend->lock);
        return gBackend->signalEnabled;
    };
    agent.gpsSetGpsSignal = [](bool enable) {
        std::lock_guard<std::mutex> guard(gBackend->lock);
        gBackend->signalEnabled = enable;
    };
    return agent;
}

const QAndroidLocationAgent kFakeLocationAgent = makeFakeLocationAgent();

class TestGpsService final
    : public EmulatorController::WithCallbackMethod_streamGps<
              EmulatorController::Service> {
public:
    explicit TestGpsService(GpsStream* stream) : mStream(stream) {}

    ::grpc::Status setGps(::grpc::ServerContext* /*context*/,
                          const GpsState* request,
                          ::google::protobuf::Empty* /*reply*/) override {
        return mStream->setGps(*request);
    }

    ::grpc::Status getGps(::grpc::ServerContext* /*context*/,
                          const ::google::protobuf::Empty* /*request*/,
                          GpsState* reply) override {
        return mStream->getGps(reply);
    }

    ::grpc::ServerWriteReactor<GpsState>* streamGps(
            ::grpc::CallbackServerContext* /*context*/,
            const ::google::protobuf::Empty* /*request*/) override {
        return mStream->streamGps();
    }

private:
    GpsStream* mStream;
};

class GpsStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        mBackend = std::make_unique<FakeLocationBackend>();
        gBackend = mBackend.get();
        mLooper = std::make_unique<FakeMainLooper>();
        mStream = std::make_unique<GpsStream>(
                &kFakeLocationAgent,
                [this](GpsStream::Task t) { mLooper->runAsync(std::move(t)); },
                [this](GpsStream::Task t) { mLooper->runSync(std::move(t)); },
                /*registerGlobalObserver=*/false);
        mService = std::make_unique<TestGpsService>(mStream.get());

        grpc::ServerBuilder builder;
        builder.RegisterService(mService.get());
        mServer = builder.BuildAndStart();
        ASSERT_NE(mServer, nullptr);

        auto channel = mServer->InProcessChannel(grpc::ChannelArguments());
        mStub = EmulatorController::NewStub(channel);
    }

    void TearDown() override {
        if (mLooper) {
            mLooper->resume();
        }
        if (mServer) {
            mServer->Shutdown(std::chrono::system_clock::now() +
                              std::chrono::seconds(1));
            mServer->Wait();
        }
        if (mStream) {
            EXPECT_EQ(mStream->subscriberCount(), 0u);
        }
        mService.reset();
        mStream.reset();
        if (mLooper) {
            mLooper->stop();
        }
        mLooper.reset();
        gBackend = nullptr;
        mBackend.reset();
    }

    bool waitForSubscriberCount(size_t expected) {
        const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (mStream->subscriberCount() == expected) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return mStream->subscriberCount() == expected;
    }

    std::unique_ptr<FakeLocationBackend> mBackend;
    std::unique_ptr<FakeMainLooper> mLooper;
    std::unique_ptr<GpsStream> mStream;
    std::unique_ptr<TestGpsService> mService;
    std::unique_ptr<grpc::Server> mServer;
    std::unique_ptr<EmulatorController::Stub> mStub;
};

TEST_F(GpsStreamTest, SetGpsIsNonBlockingAndPreservesFifoReadAfterWrite) {
    // Pause the main looper: setGps must still return immediately without
    // blocking on the looper.
    mLooper->pause();

    {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(2));
        GpsState req;
        req.set_latitude(52.3676);
        req.set_longitude(4.9041);
        req.set_altitude(12.5);
        req.set_speed(15.0);
        req.set_bearing(90.0);
        req.set_satellites(9);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }
    EXPECT_GE(mLooper->pendingCount(), 1u);

    // Resume the looper; an immediate getGps drains prior setGps tasks in FIFO
    // order and returns the updated fix.
    mLooper->resume();
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
        EXPECT_DOUBLE_EQ(reply.latitude(), 52.3676);
        EXPECT_DOUBLE_EQ(reply.longitude(), 4.9041);
        EXPECT_DOUBLE_EQ(reply.altitude(), 12.5);
        EXPECT_DOUBLE_EQ(reply.speed(), 15.0);
        EXPECT_DOUBLE_EQ(reply.bearing(), 90.0);
        EXPECT_EQ(reply.satellites(), 9);
        ASSERT_TRUE(reply.has_signal_enabled());
        EXPECT_TRUE(reply.signal_enabled());
    }
}

TEST_F(GpsStreamTest, RoundTripsHostMetadataAndPassesFixTimestampToAgent) {
    // Set full optional metadata + signal_enabled = false.
    {
        grpc::ClientContext ctx;
        GpsState req;
        req.set_latitude(48.8566);
        req.set_longitude(2.3522);
        req.set_satellites(7);
        req.set_signal_enabled(false);
        req.set_accuracy_meters(4.5);
        req.set_vertical_accuracy_meters(6.0);
        req.set_speed_accuracy_mps(0.5);
        req.set_bearing_accuracy_degrees(2.25);
        req.set_timestamp_ms(1700000000123LL);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }

    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
        ASSERT_TRUE(reply.has_signal_enabled());
        EXPECT_FALSE(reply.signal_enabled());
        ASSERT_TRUE(reply.has_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.accuracy_meters(), 4.5);
        ASSERT_TRUE(reply.has_vertical_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.vertical_accuracy_meters(), 6.0);
        ASSERT_TRUE(reply.has_speed_accuracy_mps());
        EXPECT_DOUBLE_EQ(reply.speed_accuracy_mps(), 0.5);
        ASSERT_TRUE(reply.has_bearing_accuracy_degrees());
        EXPECT_DOUBLE_EQ(reply.bearing_accuracy_degrees(), 2.25);
        ASSERT_TRUE(reply.has_timestamp_ms());
        EXPECT_EQ(reply.timestamp_ms(), 1700000000123LL);
    }

    // Verify gpsSendLoc received the caller's exact UTC timeval.
    {
        std::lock_guard<std::mutex> guard(mBackend->lock);
        EXPECT_EQ(mBackend->lastTimeSec, 1700000000LL);
        EXPECT_EQ(mBackend->lastTimeUsec, 123000LL);
    }

    // Subsequent update omitting optional accuracies and signal preserves them,
    // while omitting timestamp_ms clears it.
    {
        grpc::ClientContext ctx;
        GpsState req;
        req.set_latitude(48.8570);
        req.set_longitude(2.3525);
        req.set_satellites(8);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }

    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
        EXPECT_DOUBLE_EQ(reply.latitude(), 48.8570);
        EXPECT_FALSE(reply.signal_enabled());
        ASSERT_TRUE(reply.has_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.accuracy_meters(), 4.5);
        ASSERT_TRUE(reply.has_vertical_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.vertical_accuracy_meters(), 6.0);
        ASSERT_TRUE(reply.has_speed_accuracy_mps());
        EXPECT_DOUBLE_EQ(reply.speed_accuracy_mps(), 0.5);
        ASSERT_TRUE(reply.has_bearing_accuracy_degrees());
        EXPECT_DOUBLE_EQ(reply.bearing_accuracy_degrees(), 2.25);
        EXPECT_FALSE(reply.has_timestamp_ms());
    }

    // Explicit zero values for all optional metadata fields are accepted,
    // normalized, and preserved.
    {
        grpc::ClientContext ctx;
        GpsState req;
        req.set_latitude(48.8575);
        req.set_longitude(2.3530);
        req.set_satellites(8);
        req.set_accuracy_meters(-0.0);
        req.set_vertical_accuracy_meters(0.0);
        req.set_speed_accuracy_mps(0.0);
        req.set_bearing_accuracy_degrees(0.0);
        req.set_timestamp_ms(0);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
        ASSERT_TRUE(reply.has_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.accuracy_meters(), 0.0);
        EXPECT_FALSE(std::signbit(reply.accuracy_meters()));
        ASSERT_TRUE(reply.has_vertical_accuracy_meters());
        EXPECT_DOUBLE_EQ(reply.vertical_accuracy_meters(), 0.0);
        ASSERT_TRUE(reply.has_speed_accuracy_mps());
        EXPECT_DOUBLE_EQ(reply.speed_accuracy_mps(), 0.0);
        ASSERT_TRUE(reply.has_bearing_accuracy_degrees());
        EXPECT_DOUBLE_EQ(reply.bearing_accuracy_degrees(), 0.0);
        ASSERT_TRUE(reply.has_timestamp_ms());
        EXPECT_EQ(reply.timestamp_ms(), 0);
    }

    // Far-future Year 2038+ timestamp preserves full int64_t metadata while
    // clamping timeval::tv_sec cleanly to a non-negative platform value.
    constexpr int64_t kFutureTimestampMs = 2500000000123LL;
    {
        grpc::ClientContext ctx;
        GpsState req;
        req.set_latitude(48.8580);
        req.set_longitude(2.3535);
        req.set_satellites(8);
        req.set_timestamp_ms(kFutureTimestampMs);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
        ASSERT_TRUE(reply.has_timestamp_ms());
        EXPECT_EQ(reply.timestamp_ms(), kFutureTimestampMs);
    }
    {
        std::lock_guard<std::mutex> guard(mBackend->lock);
        EXPECT_GE(mBackend->lastTimeSec, 0LL);
        EXPECT_GE(mBackend->lastTimeUsec, 0LL);
    }
}

TEST_F(GpsStreamTest, RejectsInvalidOptionalMetadataSynchronously) {
    // Seed valid metadata first and confirm invalid requests never mutate it.
    {
        grpc::ClientContext ctx;
        GpsState valid;
        valid.set_latitude(37.422);
        valid.set_longitude(-122.084);
        valid.set_satellites(6);
        valid.set_accuracy_meters(5.0);
        valid.set_timestamp_ms(1700000000000LL);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, valid, &empty).ok());
    }
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
    }
    const int callsBeforeInvalid = [this]() {
        std::lock_guard<std::mutex> guard(mBackend->lock);
        return mBackend->sendLocCalls;
    }();

    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();

    auto expectInvalid = [this](const GpsState& req) {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        const auto status = mStub->setGps(&ctx, req, &empty);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    };

    {
        GpsState r;
        r.set_accuracy_meters(-1.0);
        expectInvalid(r);
    }
    {
        GpsState r;
        r.set_vertical_accuracy_meters(kNan);
        expectInvalid(r);
    }
    {
        GpsState r;
        r.set_speed_accuracy_mps(kInf);
        expectInvalid(r);
    }
    {
        GpsState r;
        r.set_bearing_accuracy_degrees(-kInf);
        expectInvalid(r);
    }
    {
        GpsState r;
        r.set_bearing_accuracy_degrees(-0.5);
        expectInvalid(r);
    }
    {
        GpsState r;
        r.set_timestamp_ms(-1);
        expectInvalid(r);
    }

    // Drain looper and confirm neither sendLocCalls nor metadata changed.
    GpsState reply;
    grpc::ClientContext ctx;
    google::protobuf::Empty empty;
    ASSERT_TRUE(mStub->getGps(&ctx, empty, &reply).ok());
    ASSERT_TRUE(reply.has_accuracy_meters());
    EXPECT_DOUBLE_EQ(reply.accuracy_meters(), 5.0);
    ASSERT_TRUE(reply.has_timestamp_ms());
    EXPECT_EQ(reply.timestamp_ms(), 1700000000000LL);
    std::lock_guard<std::mutex> guard(mBackend->lock);
    EXPECT_EQ(mBackend->sendLocCalls, callsBeforeInvalid);
}

TEST_F(GpsStreamTest, StreamsInitialStateCrossClientUpdatesAndExternalChanges) {
    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    google::protobuf::Empty emptyReq;
    auto reader = mStub->streamGps(&streamCtx, emptyReq);

    // 1. Initial state emitted immediately.
    GpsState evt;
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 37.422);
    EXPECT_DOUBLE_EQ(evt.longitude(), -122.084);
    EXPECT_TRUE(evt.signal_enabled());
    EXPECT_FALSE(evt.has_accuracy_meters());

    // 2. Cross-client setGps delivers updated coordinates and metadata.
    {
        grpc::ClientContext setCtx;
        GpsState req;
        req.set_latitude(52.3676);
        req.set_longitude(4.9041);
        req.set_satellites(10);
        req.set_accuracy_meters(3.0);
        req.set_timestamp_ms(1700000000000LL);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&setCtx, req, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 52.3676);
    EXPECT_EQ(evt.satellites(), 10);
    ASSERT_TRUE(evt.has_accuracy_meters());
    EXPECT_DOUBLE_EQ(evt.accuracy_meters(), 3.0);
    ASSERT_TRUE(evt.has_timestamp_ms());
    EXPECT_EQ(evt.timestamp_ms(), 1700000000000LL);

    // 3. External update (e.g. Qt Location UI / telnet geo fix) notifies stream
    // and clears stale gRPC fix timestamp.
    {
        std::lock_guard<std::mutex> guard(mBackend->lock);
        mBackend->latitude = 35.6762;
        mBackend->longitude = 139.6503;
        mBackend->signalEnabled = false;
    }
    mStream->onExternalLocationChanged();
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 35.6762);
    EXPECT_DOUBLE_EQ(evt.longitude(), 139.6503);
    EXPECT_FALSE(evt.signal_enabled());
    EXPECT_FALSE(evt.has_timestamp_ms());

    streamCtx.TryCancel();
    (void)reader->Finish();
    EXPECT_TRUE(waitForSubscriberCount(0u));
}

TEST_F(GpsStreamTest, DeduplicatesIdenticalUpdatesOnStream) {
    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    google::protobuf::Empty emptyReq;
    auto reader = mStub->streamGps(&streamCtx, emptyReq);

    GpsState evt;
    ASSERT_TRUE(reader->Read(&evt));

    GpsState fix1;
    fix1.set_latitude(52.3676);
    fix1.set_longitude(4.9041);
    fix1.set_satellites(8);
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, fix1, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 52.3676);

    // Repeating the identical fix must be suppressed; the next streamed event
    // must be the subsequent distinct coordinate update.
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, fix1, &empty).ok());
    }
    {
        grpc::ClientContext ctx;
        GpsState fix2 = fix1;
        fix2.set_latitude(52.3700);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, fix2, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 52.3700);

    streamCtx.TryCancel();
    (void)reader->Finish();
    EXPECT_TRUE(waitForSubscriberCount(0u));
}

TEST_F(GpsStreamTest, DestructionWithPendingAsyncTasksIsSafe) {
    mLooper->pause();
    for (int i = 0; i < 5; ++i) {
        grpc::ClientContext ctx;
        GpsState req;
        req.set_latitude(50.0 + static_cast<double>(i));
        req.set_longitude(4.0);
        req.set_satellites(8);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&ctx, req, &empty).ok());
    }
    EXPECT_EQ(mLooper->pendingCount(), 5u);

    // Shut down server and destroy GpsStream while tasks are still queued.
    mServer->Shutdown(std::chrono::system_clock::now() +
                      std::chrono::seconds(1));
    mServer->Wait();
    mServer.reset();
    mService.reset();
    mStream.reset();

    // Resuming the looper executes the queued closures safely as no-ops.
    mLooper->resume();
    mLooper->stop();
    std::lock_guard<std::mutex> guard(mBackend->lock);
    EXPECT_EQ(mBackend->sendLocCalls, 0);
}

TEST_F(GpsStreamTest, MultipleConcurrentStreamsIsolateCancellation) {
    grpc::ClientContext ctx1;
    ctx1.set_deadline(std::chrono::system_clock::now() +
                      std::chrono::seconds(5));
    grpc::ClientContext ctx2;
    ctx2.set_deadline(std::chrono::system_clock::now() +
                      std::chrono::seconds(5));
    google::protobuf::Empty emptyReq;
    auto reader1 = mStub->streamGps(&ctx1, emptyReq);
    auto reader2 = mStub->streamGps(&ctx2, emptyReq);

    GpsState evt1;
    GpsState evt2;
    ASSERT_TRUE(reader1->Read(&evt1));
    ASSERT_TRUE(reader2->Read(&evt2));
    EXPECT_EQ(mStream->subscriberCount(), 2u);

    ctx1.TryCancel();
    (void)reader1->Finish();
    EXPECT_TRUE(waitForSubscriberCount(1u));

    {
        grpc::ClientContext setCtx;
        GpsState req;
        req.set_latitude(40.7128);
        req.set_longitude(-74.0060);
        req.set_satellites(9);
        google::protobuf::Empty empty;
        ASSERT_TRUE(mStub->setGps(&setCtx, req, &empty).ok());
    }
    ASSERT_TRUE(reader2->Read(&evt2));
    EXPECT_DOUBLE_EQ(evt2.latitude(), 40.7128);

    ctx2.TryCancel();
    (void)reader2->Finish();
    EXPECT_TRUE(waitForSubscriberCount(0u));
}

TEST(GpsStreamAgentTest, ReturnsUnimplementedWhenAgentMissing) {
    GpsStream stream(
            nullptr, [](GpsStream::Task t) { t(); },
            [](GpsStream::Task t) { t(); }, /*registerGlobalObserver=*/false);
    TestGpsService service(&stream);

    grpc::ServerBuilder builder;
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);

    auto stub = EmulatorController::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));
    {
        grpc::ClientContext ctx;
        GpsState req;
        google::protobuf::Empty empty;
        EXPECT_EQ(stub->setGps(&ctx, req, &empty).error_code(),
                  grpc::StatusCode::UNIMPLEMENTED);
    }
    {
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        GpsState reply;
        EXPECT_EQ(stub->getGps(&ctx, empty, &reply).error_code(),
                  grpc::StatusCode::UNIMPLEMENTED);
    }
    {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(5));
        google::protobuf::Empty empty;
        auto reader = stub->streamGps(&ctx, empty);
        GpsState msg;
        EXPECT_FALSE(reader->Read(&msg));
        EXPECT_EQ(reader->Finish().error_code(),
                  grpc::StatusCode::UNIMPLEMENTED);
    }

    server->Shutdown(std::chrono::system_clock::now() +
                     std::chrono::seconds(1));
    server->Wait();
}

TEST(GpsStreamGlobalObserverTest,
     SuppressesDuplicateSetGpsAndForwardsExternal) {
    // Wire QAndroidLocationAgent directly to the real android_gps_* functions
    // so registerGlobalObserver=true exercises ScopedSuppressExternalNotify and
    // external observer propagation end to end.
    QAndroidLocationAgent realGpsAgent{};
    realGpsAgent.gpsIsSupported = []() -> bool { return true; };
    realGpsAgent.gpsSendLoc = [](double latitude, double longitude,
                                 double elevation, double velocity,
                                 double heading, int nSatellites,
                                 const struct timeval* time) {
        android_gps_send_location(latitude, longitude, elevation, velocity,
                                  heading, nSatellites, time);
    };
    realGpsAgent.gpsGetLoc = [](double* outLatitude, double* outLongitude,
                                double* outElevation, double* outVelocity,
                                double* outHeading,
                                int* outNSatellites) -> int {
        return android_gps_get_location(outLatitude, outLongitude, outElevation,
                                        outVelocity, outHeading,
                                        outNSatellites);
    };
    realGpsAgent.gpsGetPassiveUpdate = []() -> bool {
        return android_gps_get_passive_update();
    };
    realGpsAgent.gpsGetGpsSignal = []() -> bool {
        return android_gps_get_gps_signal();
    };
    realGpsAgent.gpsSetGpsSignal = [](bool enable) {
        android_gps_set_gps_signal(enable);
    };

    android_gps_set_gps_signal(true);
    GpsStream stream(
            &realGpsAgent, [](GpsStream::Task t) { t(); },
            [](GpsStream::Task t) { t(); }, /*registerGlobalObserver=*/true);
    TestGpsService service(&stream);

    grpc::ServerBuilder builder;
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    auto stub = EmulatorController::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));

    grpc::ClientContext streamCtx;
    streamCtx.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
    google::protobuf::Empty emptyReq;
    auto reader = stub->streamGps(&streamCtx, emptyReq);

    GpsState evt;
    ASSERT_TRUE(reader->Read(&evt));

    // setGps updating both signal_enabled and coordinates must emit ONE atomic
    // event (ScopedSuppressExternalNotify suppresses intermediate signal
    // event).
    {
        grpc::ClientContext setCtx;
        GpsState req;
        req.set_latitude(51.5074);
        req.set_longitude(-0.1278);
        req.set_satellites(9);
        req.set_signal_enabled(false);
        req.set_timestamp_ms(1700000000000LL);
        google::protobuf::Empty empty;
        ASSERT_TRUE(stub->setGps(&setCtx, req, &empty).ok());
    }
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 51.5074);
    ASSERT_TRUE(evt.has_signal_enabled());
    EXPECT_FALSE(evt.signal_enabled());
    ASSERT_TRUE(evt.has_timestamp_ms());

    // Direct external android_gps_send_location() must notify streamGps and
    // clear stale gRPC timestamp_ms.
    struct timeval tv;
    tv.tv_sec = 1700000010;
    tv.tv_usec = 0;
    android_gps_send_location(35.6762, 139.6503, 10.0, 0.0, 0.0, 6, &tv);
    ASSERT_TRUE(reader->Read(&evt));
    EXPECT_DOUBLE_EQ(evt.latitude(), 35.6762);
    EXPECT_FALSE(evt.has_timestamp_ms());

    streamCtx.TryCancel();
    (void)reader->Finish();
    server->Shutdown(std::chrono::system_clock::now() +
                     std::chrono::seconds(1));
    server->Wait();
    android_gps_set_gps_signal(true);
}

}  // namespace
}  // namespace control
}  // namespace emulation
}  // namespace android
