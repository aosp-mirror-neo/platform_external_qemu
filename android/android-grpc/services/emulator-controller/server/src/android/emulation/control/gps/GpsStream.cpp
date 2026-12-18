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

#ifdef _MSC_VER
#include "msvc-posix.h"
#else
#include <sys/time.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

#include "aemu/base/async/ThreadLooper.h"
#include "android/gps.h"
#include "google/protobuf/util/message_differencer.h"

namespace android {
namespace emulation {
namespace control {
namespace {

// Prevents intermediate notifications while a specific GpsStream::Core applies
// both gpsSetGpsSignal() and gpsSendLoc() in one logical update.
thread_local const void* tSuppressingCore = nullptr;

class ScopedSuppressExternalNotify {
public:
    explicit ScopedSuppressExternalNotify(const void* core)
        : mPrevious(tSuppressingCore) {
        tSuppressingCore = core;
    }
    ~ScopedSuppressExternalNotify() { tSuppressingCore = mPrevious; }

private:
    const void* mPrevious;
};

double normalizeNonNegativeZero(double value) {
    return value == 0.0 ? 0.0 : value;
}

class ErrorGpsWriteReactor : public ::grpc::ServerWriteReactor<GpsState> {
public:
    explicit ErrorGpsWriteReactor(const ::grpc::Status& status) {
        Finish(status);
    }

    void OnDone() override { delete this; }
};

::grpc::Status validateNonNegativeFinite(const char* fieldName,
                                         double value,
                                         const char* unit) {
    if (!std::isfinite(value) || value < 0.0) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                std::string("Failed to set GPS state: GpsState.") + fieldName +
                        " (" + std::to_string(value) +
                        ") is invalid; expected a finite value >= 0.0 " + unit +
                        ".");
    }
    return ::grpc::Status::OK;
}

::grpc::Status validateGpsRequest(const GpsState& request) {
    if (request.has_accuracy_meters()) {
        if (auto s = validateNonNegativeFinite(
                    "accuracy_meters", request.accuracy_meters(), "meters");
            !s.ok()) {
            return s;
        }
    }
    if (request.has_vertical_accuracy_meters()) {
        if (auto s = validateNonNegativeFinite(
                    "vertical_accuracy_meters",
                    request.vertical_accuracy_meters(), "meters");
            !s.ok()) {
            return s;
        }
    }
    if (request.has_speed_accuracy_mps()) {
        if (auto s = validateNonNegativeFinite(
                    "speed_accuracy_mps", request.speed_accuracy_mps(), "m/s");
            !s.ok()) {
            return s;
        }
    }
    if (request.has_bearing_accuracy_degrees()) {
        if (auto s = validateNonNegativeFinite(
                    "bearing_accuracy_degrees",
                    request.bearing_accuracy_degrees(), "degrees");
            !s.ok()) {
            return s;
        }
    }
    if (request.has_timestamp_ms() && request.timestamp_ms() < 0) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                "Failed to set GPS state: GpsState.timestamp_ms (" +
                        std::to_string(request.timestamp_ms()) +
                        ") is negative; expected Unix epoch milliseconds >= 0.");
    }
    return ::grpc::Status::OK;
}

struct timeval buildFixTimeval(const GpsState& request) {
    struct timeval tVal;
    std::memset(&tVal, 0, sizeof(tVal));
    if (request.has_timestamp_ms()) {
        const int64_t ms = request.timestamp_ms();
        // Clamp tv_sec to the largest representable value on this platform's
        // struct timeval (32-bit signed long on Windows) so large int64
        // timestamps never wrap negative across the QAndroidLocationAgent ABI,
        // while the full int64_t timestamp_ms is preserved in host metadata.
        const int64_t maxTvSec = static_cast<int64_t>(
                (std::numeric_limits<decltype(tVal.tv_sec)>::max)());
        const int64_t rawSec = ms / 1000;
        if (rawSec >= maxTvSec) {
            tVal.tv_sec = static_cast<decltype(tVal.tv_sec)>(maxTvSec);
            tVal.tv_usec = 0;
        } else {
            tVal.tv_sec = static_cast<decltype(tVal.tv_sec)>(rawSec);
            tVal.tv_usec =
                    static_cast<decltype(tVal.tv_usec)>((ms % 1000) * 1000);
        }
        return tVal;
    }
    const auto now = std::chrono::system_clock::now();
    const auto duration = now.time_since_epoch();
    const auto seconds =
            std::chrono::duration_cast<std::chrono::seconds>(duration);
    const auto microseconds =
            std::chrono::duration_cast<std::chrono::microseconds>(duration) -
            std::chrono::duration_cast<std::chrono::seconds>(duration);
    tVal.tv_sec = static_cast<decltype(tVal.tv_sec)>(seconds.count());
    tVal.tv_usec = static_cast<decltype(tVal.tv_usec)>(microseconds.count());
    return tVal;
}

struct HostGpsMetadata {
    std::optional<double> accuracyMeters;
    std::optional<double> verticalAccuracyMeters;
    std::optional<double> speedAccuracyMps;
    std::optional<double> bearingAccuracyDegrees;
    std::optional<int64_t> timestampMs;
};

}  // namespace

class GpsStreamWriter : public ::grpc::ServerWriteReactor<GpsState> {
public:
    explicit GpsStreamWriter(std::shared_ptr<GpsStream::Core> core)
        : mCore(std::move(core)) {}

    ~GpsStreamWriter() override { unsubscribe(); }

    // Called by Core while holding Core::mSubscribersLock.
    // Lock order: Core::mSubscribersLock -> GpsStreamWriter::mWriteLock.
    void push(const GpsState& state) {
        std::lock_guard<std::mutex> lock(mWriteLock);
        if (mClosed) {
            return;
        }
        if (mWriting) {
            if (mPending.has_value() &&
                google::protobuf::util::MessageDifferencer::Equals(state,
                                                                   *mPending)) {
                return;
            }
            mPending = state;
            return;
        }
        if (mHasLastSent && google::protobuf::util::MessageDifferencer::Equals(
                                    state, mInFlight)) {
            return;
        }
        mInFlight = state;
        mHasLastSent = true;
        mWriting = true;
        StartWrite(&mInFlight);
    }

    void OnWriteDone(bool ok) override {
        bool shouldClose = false;
        bool shouldFinish = false;
        {
            std::lock_guard<std::mutex> lock(mWriteLock);
            mWriting = false;
            if (!ok || mClosed) {
                mClosed = true;
                mPending.reset();
                shouldClose = true;
                if (!mFinished) {
                    mFinished = true;
                    shouldFinish = true;
                }
            } else if (mPending.has_value()) {
                GpsState next = std::move(*mPending);
                mPending.reset();
                if (!google::protobuf::util::MessageDifferencer::Equals(
                            next, mInFlight)) {
                    mInFlight = std::move(next);
                    mHasLastSent = true;
                    mWriting = true;
                    StartWrite(&mInFlight);
                }
            }
        }
        if (shouldClose) {
            unsubscribe();
            if (shouldFinish) {
                Finish(::grpc::Status::CANCELLED);
            }
        }
    }

    void OnCancel() override {
        unsubscribe();
        bool shouldFinish = false;
        {
            std::lock_guard<std::mutex> lock(mWriteLock);
            mClosed = true;
            mPending.reset();
            if (!mFinished) {
                mFinished = true;
                shouldFinish = true;
            }
        }
        if (shouldFinish) {
            Finish(::grpc::Status::CANCELLED);
        }
    }

    void OnDone() override {
        unsubscribe();
        {
            std::lock_guard<std::mutex> lock(mWriteLock);
            mClosed = true;
            mPending.reset();
        }
        delete this;
    }

private:
    void unsubscribe();

    std::shared_ptr<GpsStream::Core> mCore;
    std::mutex mWriteLock;
    bool mWriting = false;
    bool mClosed = false;
    bool mFinished = false;
    bool mHasLastSent = false;
    GpsState mInFlight;
    std::optional<GpsState> mPending;
};

struct GpsStream::Core {
    Core(const QAndroidLocationAgent* agent,
         Runner asyncRunner,
         Runner syncRunner)
        : mAgent(agent),
          mAsyncRunner(std::move(asyncRunner)),
          mSyncRunner(std::move(syncRunner)) {}

    void shutdown() {
        std::lock_guard<std::mutex> lock(mLifecycleLock);
        mShuttingDown = true;
        mAgent = nullptr;
    }

    bool readStateLockedAgent(const QAndroidLocationAgent* agent,
                              GpsState* out) const {
        if (!agent || !agent->gpsGetLoc || !out) {
            return false;
        }
        double lat = 0.0;
        double lon = 0.0;
        double elevation = 0.0;
        double speed = 0.0;
        double heading = 0.0;
        int32_t count = 0;

        out->Clear();
        if (agent->gpsGetPassiveUpdate) {
            out->set_passiveupdate(agent->gpsGetPassiveUpdate());
        }
        agent->gpsGetLoc(&lat, &lon, &elevation, &speed, &heading, &count);
        out->set_latitude(lat);
        out->set_longitude(lon);
        out->set_speed(speed);
        out->set_bearing(heading);
        out->set_altitude(elevation);
        out->set_satellites(count);
        if (agent->gpsGetGpsSignal) {
            out->set_signal_enabled(agent->gpsGetGpsSignal());
        }

        HostGpsMetadata meta;
        {
            std::lock_guard<std::mutex> lock(mMetadataLock);
            meta = mMetadata;
        }
        if (meta.accuracyMeters.has_value()) {
            out->set_accuracy_meters(*meta.accuracyMeters);
        }
        if (meta.verticalAccuracyMeters.has_value()) {
            out->set_vertical_accuracy_meters(*meta.verticalAccuracyMeters);
        }
        if (meta.speedAccuracyMps.has_value()) {
            out->set_speed_accuracy_mps(*meta.speedAccuracyMps);
        }
        if (meta.bearingAccuracyDegrees.has_value()) {
            out->set_bearing_accuracy_degrees(*meta.bearingAccuracyDegrees);
        }
        if (meta.timestampMs.has_value()) {
            out->set_timestamp_ms(*meta.timestampMs);
        }
        return true;
    }

    void updateMetadataFromRequest(const GpsState& request) {
        std::lock_guard<std::mutex> lock(mMetadataLock);
        if (request.has_accuracy_meters()) {
            mMetadata.accuracyMeters =
                    normalizeNonNegativeZero(request.accuracy_meters());
        }
        if (request.has_vertical_accuracy_meters()) {
            mMetadata.verticalAccuracyMeters = normalizeNonNegativeZero(
                    request.vertical_accuracy_meters());
        }
        if (request.has_speed_accuracy_mps()) {
            mMetadata.speedAccuracyMps =
                    normalizeNonNegativeZero(request.speed_accuracy_mps());
        }
        if (request.has_bearing_accuracy_degrees()) {
            mMetadata.bearingAccuracyDegrees = normalizeNonNegativeZero(
                    request.bearing_accuracy_degrees());
        }
        if (request.has_timestamp_ms()) {
            mMetadata.timestampMs = request.timestamp_ms();
        } else {
            mMetadata.timestampMs.reset();
        }
    }

    void clearTimestampOnExternalUpdate() {
        std::lock_guard<std::mutex> lock(mMetadataLock);
        mMetadata.timestampMs.reset();
    }

    // Lock order across all callers:
    //   s_observers_mutex -> mSubscribersLock -> (s_set_location_mutex,
    //   mMetadataLock, GpsStreamWriter::mWriteLock); mLifecycleLock is leaf.
    void publishLocked(const GpsState& state) {
        ++mStateVersion;
        mLatestState = state;
        mHasLatestState = true;
        for (GpsStreamWriter* writer : mSubscribers) {
            writer->push(state);
        }
    }

    uint64_t currentStateVersion() const {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        return mStateVersion;
    }

    void commitSetGpsAndPublish(const QAndroidLocationAgent* agent,
                                const GpsState& request) {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        updateMetadataFromRequest(request);
        GpsState current;
        if (readStateLockedAgent(agent, &current)) {
            publishLocked(current);
        }
    }

    void clearTimestampAndPublish(const QAndroidLocationAgent* agent) {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        clearTimestampOnExternalUpdate();
        GpsState current;
        if (readStateLockedAgent(agent, &current)) {
            publishLocked(current);
        }
    }

    void subscribe(GpsStreamWriter* writer,
                   uint64_t versionBeforeRead,
                   const GpsState& initialFallback) {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        mSubscribers.insert(writer);
        if (mHasLatestState && mStateVersion != versionBeforeRead) {
            writer->push(mLatestState);
        } else {
            mLatestState = initialFallback;
            mHasLatestState = true;
            writer->push(initialFallback);
        }
    }

    void unsubscribe(GpsStreamWriter* writer) {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        mSubscribers.erase(writer);
    }

    size_t subscriberCount() const {
        std::lock_guard<std::mutex> lock(mSubscribersLock);
        return mSubscribers.size();
    }

    mutable std::mutex mLifecycleLock;
    const QAndroidLocationAgent* mAgent = nullptr;
    bool mShuttingDown = false;

    Runner mAsyncRunner;
    Runner mSyncRunner;

    mutable std::mutex mMetadataLock;
    HostGpsMetadata mMetadata;

    mutable std::mutex mSubscribersLock;
    std::unordered_set<GpsStreamWriter*> mSubscribers;
    uint64_t mStateVersion = 0;
    bool mHasLatestState = false;
    GpsState mLatestState;
};

void GpsStreamWriter::unsubscribe() {
    if (mCore) {
        mCore->unsubscribe(this);
    }
}

GpsStream::GpsStream(const QAndroidLocationAgent* agent)
    : GpsStream(
              agent,
              [](Task task) {
                  android::base::ThreadLooper::runOnMainLooper(std::move(task));
              },
              [](Task task) {
                  android::base::ThreadLooper::
                          runOnMainLooperAndWaitForCompletion(std::move(task));
              },
              /*registerGlobalObserver=*/true) {}

GpsStream::GpsStream(const QAndroidLocationAgent* agent,
                     Runner asyncRunner,
                     Runner syncRunner,
                     bool registerGlobalObserver)
    : mCore(std::make_shared<Core>(agent,
                                   std::move(asyncRunner),
                                   std::move(syncRunner))) {
    if (registerGlobalObserver && agent) {
        mObserverId = android_gps_add_location_observer(this, [](void* ctx) {
            static_cast<GpsStream*>(ctx)->onExternalLocationChanged();
        });
    }
}

GpsStream::~GpsStream() {
    if (mObserverId != 0) {
        android_gps_remove_location_observer(mObserverId);
        mObserverId = 0;
    }
    mCore->shutdown();
}

::grpc::Status GpsStream::setGps(const GpsState& request) {
    {
        std::lock_guard<std::mutex> lock(mCore->mLifecycleLock);
        if (mCore->mShuttingDown) {
            return ::grpc::Status(
                    ::grpc::StatusCode::UNAVAILABLE,
                    "Failed to set GPS state: location service is shutting "
                    "down; retry after restarting the emulator.");
        }
        if (!mCore->mAgent || !mCore->mAgent->gpsSendLoc) {
            return ::grpc::Status(
                    ::grpc::StatusCode::UNIMPLEMENTED,
                    "Failed to set GPS state: QAndroidLocationAgent is not "
                    "available on this emulator.");
        }
    }
    if (const auto status = validateGpsRequest(request); !status.ok()) {
        return status;
    }

    std::weak_ptr<Core> weakCore = mCore;
    mCore->mAsyncRunner([weakCore, request]() {
        const auto core = weakCore.lock();
        if (!core) {
            return;
        }
        const QAndroidLocationAgent* agent = nullptr;
        {
            std::lock_guard<std::mutex> lock(core->mLifecycleLock);
            if (core->mShuttingDown || !core->mAgent ||
                !core->mAgent->gpsSendLoc) {
                return;
            }
            agent = core->mAgent;
        }

        {
            ScopedSuppressExternalNotify suppress(core.get());
            // Apply the signal first so the fix sent below honors it.
            if (request.has_signal_enabled() && agent->gpsSetGpsSignal) {
                agent->gpsSetGpsSignal(request.signal_enabled());
            }
            const struct timeval tVal = buildFixTimeval(request);
            agent->gpsSendLoc(request.latitude(), request.longitude(),
                              request.altitude(), request.speed(),
                              request.bearing(), request.satellites(), &tVal);
        }
        core->commitSetGpsAndPublish(agent, request);
    });

    return ::grpc::Status::OK;
}

::grpc::Status GpsStream::getGps(GpsState* reply) {
    if (!reply) {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                "Failed to get GPS state: reply pointer is null.");
    }
    {
        std::lock_guard<std::mutex> lock(mCore->mLifecycleLock);
        if (mCore->mShuttingDown) {
            return ::grpc::Status(
                    ::grpc::StatusCode::UNAVAILABLE,
                    "Failed to get GPS state: location service is shutting "
                    "down; retry after restarting the emulator.");
        }
        if (!mCore->mAgent || !mCore->mAgent->gpsGetLoc) {
            return ::grpc::Status(
                    ::grpc::StatusCode::UNIMPLEMENTED,
                    "Failed to get GPS state: QAndroidLocationAgent is not "
                    "available on this emulator.");
        }
    }

    bool ok = false;
    mCore->mSyncRunner([core = mCore, reply, &ok]() {
        const QAndroidLocationAgent* agent = nullptr;
        {
            std::lock_guard<std::mutex> lock(core->mLifecycleLock);
            if (!core->mShuttingDown) {
                agent = core->mAgent;
            }
        }
        ok = core->readStateLockedAgent(agent, reply);
    });
    if (!ok) {
        return ::grpc::Status(
                ::grpc::StatusCode::UNAVAILABLE,
                "Failed to get GPS state: location service is shutting down; "
                "retry after restarting the emulator.");
    }
    return ::grpc::Status::OK;
}

::grpc::ServerWriteReactor<GpsState>* GpsStream::streamGps() {
    const uint64_t versionBeforeRead = mCore->currentStateVersion();
    GpsState initial;
    const ::grpc::Status status = getGps(&initial);
    if (!status.ok()) {
        return new ErrorGpsWriteReactor(status);
    }
    auto* writer = new GpsStreamWriter(mCore);
    mCore->subscribe(writer, versionBeforeRead, initial);
    return writer;
}

void GpsStream::onExternalLocationChanged() {
    if (tSuppressingCore == mCore.get()) {
        return;
    }
    const QAndroidLocationAgent* agent = nullptr;
    {
        std::lock_guard<std::mutex> lock(mCore->mLifecycleLock);
        if (mCore->mShuttingDown || !mCore->mAgent) {
            return;
        }
        agent = mCore->mAgent;
    }
    // External updates (UI / console geo fix) do not provide a recorded fix
    // timestamp; clear any stale timestamp from a prior gRPC setGps call.
    mCore->clearTimestampAndPublish(agent);
}

size_t GpsStream::subscriberCount() const {
    return mCore->subscriberCount();
}

}  // namespace control
}  // namespace emulation
}  // namespace android
