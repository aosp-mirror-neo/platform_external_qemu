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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "android/emulation/control/location_agent.h"
#include "emulator_controller.pb.h"

namespace android {
namespace emulation {
namespace control {

// Bridges EmulatorController v1 GPS RPCs (`setGps`, `getGps`, `streamGps`) to
// `QAndroidLocationAgent` without blocking gRPC worker threads on `setGps`.
//
// Preserves FIFO read-after-write ordering by dispatching `setGps` via the
// async main-looper runner and `getGps` / initial `streamGps` reads via the
// sync main-looper runner, stores host-only optional accuracy and fix-timestamp
// metadata, and broadcasts coalesced, deduplicated updates to `streamGps`
// subscribers across gRPC, UI, and console callers.
//
// Thread-safe; `agent` (if non-null) must outlive this instance and any queued
// async main-looper tasks (guaranteed for the process-global location agent).
class GpsStream {
public:
    using Task = std::function<void()>;
    using Runner = std::function<void(Task)>;

    explicit GpsStream(const QAndroidLocationAgent* agent);
    GpsStream(const QAndroidLocationAgent* agent,
              Runner asyncRunner,
              Runner syncRunner,
              bool registerGlobalObserver);
    ~GpsStream();

    GpsStream(const GpsStream&) = delete;
    GpsStream& operator=(const GpsStream&) = delete;

    // Validates optional metadata synchronously and schedules the GPS mutation
    // asynchronously on the main looper.
    ::grpc::Status setGps(const GpsState& request);

    // Reads the current GPS coordinates, signal switch, and host-side optional
    // metadata synchronously on the main looper.
    ::grpc::Status getGps(GpsState* reply);

    // Returns a gRPC reactor (owned by the gRPC runtime and self-deleted in
    // OnDone) that immediately emits the current `GpsState` and streams
    // subsequent updates, coalescing bursts to the newest state.
    ::grpc::ServerWriteReactor<GpsState>* streamGps();

    // Notifies active `streamGps` subscribers of an external GPS state change
    // (such as Location UI or telnet `geo fix`). Exposed for unit tests.
    void onExternalLocationChanged();

    // Returns the number of currently active `streamGps` subscribers (tests).
    size_t subscriberCount() const;

private:
    struct Core;
    friend class GpsStreamWriter;

    std::shared_ptr<Core> mCore;
    uint64_t mObserverId = 0;
};

}  // namespace control
}  // namespace emulation
}  // namespace android
