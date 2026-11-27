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

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Prevent Windows macro collisions with enum values in VehicleHalProto.proto.
#ifdef ERROR
#undef ERROR
#endif
#ifdef ERROR_INVALID_OPERATION
#undef ERROR_INVALID_OPERATION
#endif
#include "VehicleHalProto.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

// Alias for the VehicleHalProto protobuf package so this bridge can be shared
// directly with emu-main-next (where VehicleHalProto uses `package vhal_proto`).
namespace vhal_proto_ns = ::emulator;

// Transport-agnostic coordinator for VHAL event streams (b/586611106).
//
// Guarantees that every new subscriber receives the current VHAL property
// configurations (`GET_CONFIG_ALL_RESP`) and current property values
// (`GET_PROPERTY_ALL_RESP`) strictly before any incremental updates
// (`SET_PROPERTY_ASYNC` or direct command responses) on that stream, without
// disturbing already-initialized subscribers or requiring clients to manually
// coordinate initial snapshot requests.
//
// Reconnect semantics:
// - Already-initialized subscribers intentionally remain initialized across
//   guest VHAL disconnect/reconnect transitions so live streams do not receive
//   unsolicited snapshot re-emissions; they continue receiving live updates
//   from the new session. Clients that need a fresh full snapshot after a VHAL
//   restart can send explicit `GET_CONFIG_ALL_CMD` / `GET_PROPERTY_ALL_CMD`
//   requests or open a new subscription.
//
// Threading & lock ordering:
// - All public methods are thread-safe.
// - Both `mSendToGuest` and subscriber `EventCallback`s are invoked outside
//   `mMutex` so outer VM locks (e.g. QEMU VmLock) and re-entrant
//   `subscribe()` / `unsubscribe()` calls can never deadlock.
class CarVhalEventBridge {
public:
    using SubscriptionId = uint64_t;
    using EventCallback = std::function<void(std::string_view serializedMsg)>;
    using SendToGuestCallback =
            std::function<void(std::string_view serializedMsg)>;
    // Transport callback that receives a `shouldSend` predicate verified after
    // acquiring the outer transport lock (e.g. QEMU VmLock) so stale snapshot
    // commands from an older guest connection generation are never sent onto a
    // newer connection.
    using ConditionalSendToGuestCallback = std::function<void(
            std::string_view serializedMsg,
            const std::function<bool()>& shouldSend)>;

    static constexpr SubscriptionId kInvalidSubscriptionId = 0;
    static constexpr size_t kMaxSubscribers = 64;
    static constexpr size_t kMaxSnapshotBytes = 8 * 1024 * 1024;
    static constexpr size_t kMaxBufferedPreInitMessages = 1024;
    static constexpr size_t kMaxBufferedPreInitBytes = 4 * 1024 * 1024;
    static constexpr size_t kMaxTotalBufferedPreInitBytes = 16 * 1024 * 1024;
    static constexpr size_t kMaxCallbackQueueMessages = 2048;
    static constexpr size_t kMaxCallbackQueueBytes = 24 * 1024 * 1024;
    static constexpr size_t kMaxPendingOriginEntries = 256;

    explicit CarVhalEventBridge(SendToGuestCallback sendToGuest);
    explicit CarVhalEventBridge(ConditionalSendToGuestCallback sendToGuest);

    // Notifies the bridge when the guest VHAL connects or disconnects on the
    // underlying transport (e.g. `qemud:car`).
    void onGuestConnectionChanged(bool connected);

    // Processes an inbound serialized `EmulatorMessage` from the guest VHAL.
    void onGuestMessage(std::string_view serializedMsg);

    // Tracks an outbound serialized `EmulatorMessage` sent explicitly by a
    // client (e.g. via `CarService.sendCarEvent`), so explicit client
    // `GET_CONFIG_ALL_CMD` / `GET_PROPERTY_ALL_CMD` requests still deliver
    // responses to already-initialized subscribers. When `transportAccepted` is
    // true (observed after the transport confirmed an active client), the
    // request is recorded even if `onGuestConnectionChanged(true)` has not yet
    // been delivered to this bridge.
    void onClientOutboundMessage(std::string_view serializedMsg,
                                 bool transportAccepted = false);

    // Registers a new event subscriber and triggers an initial VHAL snapshot
    // (`GET_CONFIG_ALL_CMD` + `GET_PROPERTY_ALL_CMD`) when the guest VHAL is
    // connected. Returns `kInvalidSubscriptionId` if `kMaxSubscribers` is
    // already reached.
    SubscriptionId subscribe(EventCallback callback);

    // Unregisters a subscriber. Once `unsubscribe()` returns on a non-callback
    // thread, any in-flight callback for `id` has completed and no further
    // callbacks will be invoked.
    void unsubscribe(SubscriptionId id);

private:
    using PayloadPtr = std::shared_ptr<const std::string>;

    enum class RequestOrigin {
        kInternal,
        kClient,
    };

    struct PendingPropertyRequest {
        RequestOrigin origin = RequestOrigin::kInternal;
        uint64_t seq = 0;
    };

    using PropKey = std::pair<int32_t, int32_t>;
    using SnapshotMap =
            std::map<PropKey, const vhal_proto_ns::VehiclePropValue*>;

    struct AnalyzedPreSnapshotAsync {
        bool analyzed = false;
        bool parsedOk = false;
        PayloadPtr keepAlive;
        vhal_proto_ns::EmulatorMessage parsed;
        std::vector<PropKey> valueKeys;
        std::vector<bool> coveredBySnapshot;
        bool hasDefaultResult = false;
        PayloadPtr defaultFilteredPayload;
    };
    using PreSnapshotAnalysisCache =
            std::unordered_map<const std::string*, AnalyzedPreSnapshotAsync>;

    struct CallbackSlot {
        explicit CallbackSlot(EventCallback cb) : callback(std::move(cb)) {}

        void enqueue(PayloadPtr payload);
        void flush();
        void deactivate();

        EventCallback callback;
        std::mutex queueMutex;
        std::condition_variable cv;
        std::deque<PayloadPtr> queue;
        size_t queueBytes = 0;
        bool loggedQueueEviction = false;
        bool active = true;
        bool delivering = false;
        std::thread::id activeDeliveryThread;
    };

    struct BufferedPreInitEvent {
        PayloadPtr payload;
        // True for SET_PROPERTY_ASYNC messages received before the
        // subscriber's initial GET_PROPERTY_ALL_RESP snapshot so they can be
        // parsed and filtered in place once the snapshot arrives without
        // retaining uncounted parsed protobuf memory in the pre-init buffer.
        bool needsPreSnapshotFilter = false;
        uint64_t arrivalSeq = 0;
    };

    struct Subscriber {
        std::shared_ptr<CallbackSlot> slot;
        bool initialized = false;
        bool loggedPreInitEviction = false;
        uint64_t minPropertySeq = 0;
        PayloadPtr configSnapshot;
        PayloadPtr propertySnapshot;
        std::deque<BufferedPreInitEvent> bufferedEvents;
        size_t bufferedBytes = 0;
    };

    void handleConfigAllRespLocked(
            std::string_view serializedMsg,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);
    void handlePropertyAllRespLocked(
            const vhal_proto_ns::EmulatorMessage& parsed,
            std::string_view serializedMsg,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);
    void applyPropertySnapshotLocked(
            Subscriber& sub,
            const PayloadPtr& payload,
            bool snapshotOk,
            const SnapshotMap& snapshotMap,
            PreSnapshotAnalysisCache* analysisCache,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);
    void handleAsyncUpdateLocked(
            std::string_view serializedMsg,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);
    void handlePassthroughMessageLocked(
            std::string_view serializedMsg,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);
    void filterPreSnapshotBufferedEventsLocked(
            Subscriber& sub,
            bool snapshotOk,
            const SnapshotMap& snapshotMap,
            PreSnapshotAnalysisCache* analysisCache);
    static AnalyzedPreSnapshotAsync& getOrAnalyzePreSnapshotAsync(
            const PayloadPtr& payload,
            const SnapshotMap& snapshotMap,
            PreSnapshotAnalysisCache* analysisCache);
    void trackBufferedPayloadAddedLocked(const PayloadPtr& payload);
    void trackBufferedPayloadRemovedLocked(const PayloadPtr& payload);
    void popFrontBufferedPreInitEventLocked(Subscriber& sub);
    void clearBufferedPreInitEventsLocked(Subscriber& sub);
    void evictSubscriberPreInitBuffersLocked(Subscriber& sub,
                                             size_t incomingBytes);
    void evictGlobalPreInitBuffersLocked(size_t incomingBytes,
                                         const PayloadPtr& incomingPayload);
    void appendBufferedPreInitEventLocked(Subscriber& sub,
                                          BufferedPreInitEvent event);
    void pushPendingConfigOriginLocked(RequestOrigin origin);
    void pushPendingPropertyOriginLocked(RequestOrigin origin);
    bool needsInternalConfigLocked() const;
    bool needsInternalPropertyLocked() const;
    void sendSnapshotCommandsIfNeeded(bool needConfigCmd,
                                      bool needPropertyCmd,
                                      uint64_t expectedGeneration);
    void sendCommandToGuest(vhal_proto_ns::MsgType msgType,
                            uint64_t expectedGeneration);
    void tryCompleteSnapshotLocked(
            Subscriber& sub,
            std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush);

    ConditionalSendToGuestCallback mSendToGuest;

    mutable std::mutex mMutex;
    SubscriptionId mNextId = 0;
    bool mGuestConnected = false;
    uint64_t mConnectionGeneration = 0;
    uint64_t mNextPropertyRequestSeq = 0;
    uint64_t mNextPreInitSeq = 0;
    std::deque<RequestOrigin> mPendingConfigOrigins;
    std::deque<PendingPropertyRequest> mPendingPropertyOrigins;
    std::map<SubscriptionId, Subscriber> mSubscribers;
    std::unordered_map<const std::string*, size_t> mBufferedPayloadRefCounts;
    size_t mTotalBufferedPreInitBytes = 0;
};

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
