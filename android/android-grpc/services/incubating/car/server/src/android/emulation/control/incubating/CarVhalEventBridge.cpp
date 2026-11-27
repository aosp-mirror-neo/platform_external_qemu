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

#include "android/emulation/control/incubating/CarVhalEventBridge.h"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

#include "aemu/base/logging/Log.h"
#include "google/protobuf/unknown_field_set.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

static_assert(CarVhalEventBridge::kMaxSnapshotBytes <=
                      static_cast<size_t>(std::numeric_limits<int>::max()),
              "kMaxSnapshotBytes must fit in protobuf ParseFromArray int");
static_assert(CarVhalEventBridge::kMaxCallbackQueueMessages >=
                      CarVhalEventBridge::kMaxBufferedPreInitMessages + 2,
              "kMaxCallbackQueueMessages must hold full initial snapshot");
static_assert(CarVhalEventBridge::kMaxCallbackQueueBytes >=
                      2 * CarVhalEventBridge::kMaxSnapshotBytes +
                              CarVhalEventBridge::kMaxBufferedPreInitBytes,
              "kMaxCallbackQueueBytes must hold full initial snapshot");

namespace {

using PropKey = std::pair<int32_t, int32_t>;

PropKey makePropKey(const vhal_proto_ns::VehiclePropValue& val) {
    return {val.prop(), val.has_area_id() ? val.area_id() : 0};
}

bool areUnknownFieldsEqual(const ::google::protobuf::UnknownFieldSet& a,
                           const ::google::protobuf::UnknownFieldSet& b) {
    if (a.empty() && b.empty()) {
        return true;
    }
    if (a.field_count() != b.field_count()) {
        return false;
    }
    for (int i = 0; i < a.field_count(); ++i) {
        const auto& fa = a.field(i);
        const auto& fb = b.field(i);
        if (fa.number() != fb.number() || fa.type() != fb.type()) {
            return false;
        }
        switch (fa.type()) {
            case ::google::protobuf::UnknownField::TYPE_VARINT:
                if (fa.varint() != fb.varint()) {
                    return false;
                }
                break;
            case ::google::protobuf::UnknownField::TYPE_FIXED32:
                if (fa.fixed32() != fb.fixed32()) {
                    return false;
                }
                break;
            case ::google::protobuf::UnknownField::TYPE_FIXED64:
                if (fa.fixed64() != fb.fixed64()) {
                    return false;
                }
                break;
            case ::google::protobuf::UnknownField::TYPE_LENGTH_DELIMITED:
                if (fa.length_delimited() != fb.length_delimited()) {
                    return false;
                }
                break;
            case ::google::protobuf::UnknownField::TYPE_GROUP:
                if (!areUnknownFieldsEqual(fa.group(), fb.group())) {
                    return false;
                }
                break;
        }
    }
    return true;
}

[[maybe_unused]] bool areUnknownFieldsEqual(const std::string& a,
                                            const std::string& b) {
    return a == b;
}

bool arePropValuesEqual(const vhal_proto_ns::VehiclePropValue& a,
                        const vhal_proto_ns::VehiclePropValue& b) {
    if (a.prop() != b.prop()) {
        return false;
    }
    const int32_t areaA = a.has_area_id() ? a.area_id() : 0;
    const int32_t areaB = b.has_area_id() ? b.area_id() : 0;
    if (areaA != areaB) {
        return false;
    }
    if (a.has_value_type() && b.has_value_type() &&
        a.value_type() != b.value_type()) {
        return false;
    }
    if (a.status() != b.status()) {
        return false;
    }
    if (a.int32_values_size() != b.int32_values_size()) {
        return false;
    }
    for (int i = 0; i < a.int32_values_size(); ++i) {
        if (a.int32_values(i) != b.int32_values(i)) {
            return false;
        }
    }
    if (a.int64_values_size() != b.int64_values_size()) {
        return false;
    }
    for (int i = 0; i < a.int64_values_size(); ++i) {
        if (a.int64_values(i) != b.int64_values(i)) {
            return false;
        }
    }
    if (a.float_values_size() != b.float_values_size()) {
        return false;
    }
    for (int i = 0; i < a.float_values_size(); ++i) {
        if (a.float_values(i) != b.float_values(i)) {
            return false;
        }
    }
    if (a.has_string_value() != b.has_string_value() ||
        a.string_value() != b.string_value()) {
        return false;
    }
    if (a.has_bytes_value() != b.has_bytes_value() ||
        a.bytes_value() != b.bytes_value()) {
        return false;
    }
    return areUnknownFieldsEqual(a.unknown_fields(), b.unknown_fields());
}

bool isAsyncValueCoveredBySnapshot(
        const vhal_proto_ns::VehiclePropValue& asyncVal,
        const std::map<PropKey, const vhal_proto_ns::VehiclePropValue*>&
                snapshotMap) {
    auto it = snapshotMap.find(makePropKey(asyncVal));
    if (it == snapshotMap.end()) {
        return false;
    }
    const vhal_proto_ns::VehiclePropValue& snapVal = *it->second;
    if (asyncVal.has_timestamp() && asyncVal.timestamp() > 0 &&
        snapVal.has_timestamp() && snapVal.timestamp() > 0) {
        if (asyncVal.timestamp() > snapVal.timestamp()) {
            return false;
        }
        if (snapVal.timestamp() > asyncVal.timestamp()) {
            return true;
        }
    }
    return arePropValuesEqual(asyncVal, snapVal);
}

}  // namespace

void CarVhalEventBridge::CallbackSlot::enqueue(PayloadPtr payload) {
    if (!payload) {
        return;
    }
    const size_t bytes = payload->size();
    std::lock_guard<std::mutex> lock(queueMutex);
    if (!active) {
        return;
    }
    if (bytes > kMaxCallbackQueueBytes) {
        if (!loggedQueueEviction) {
            loggedQueueEviction = true;
            dwarning(
                    "CarVhalEventBridge: dropping %zu-byte callback payload "
                    "exceeding %zu-byte delivery queue limit.",
                    bytes, kMaxCallbackQueueBytes);
        }
        return;
    }
    size_t evictedCount = 0;
    while (!queue.empty() &&
           (queue.size() >= kMaxCallbackQueueMessages ||
            queueBytes + bytes > kMaxCallbackQueueBytes)) {
        const size_t removed = queue.front() ? queue.front()->size() : 0;
        queueBytes = (queueBytes >= removed) ? (queueBytes - removed) : 0;
        queue.pop_front();
        ++evictedCount;
    }
    if (evictedCount > 0 && !loggedQueueEviction) {
        loggedQueueEviction = true;
        dwarning(
                "CarVhalEventBridge: subscriber delivery queue limit reached "
                "(max %zu msgs / %zu bytes); evicting oldest queued messages.",
                kMaxCallbackQueueMessages, kMaxCallbackQueueBytes);
    }
    queueBytes += bytes;
    queue.push_back(std::move(payload));
}

void CarVhalEventBridge::CallbackSlot::flush() {
    std::unique_lock<std::mutex> lock(queueMutex);
    if (delivering) {
        // Another thread is already draining `queue` in FIFO order.
        return;
    }
    delivering = true;
    activeDeliveryThread = std::this_thread::get_id();
    while (active && !queue.empty()) {
        PayloadPtr next = std::move(queue.front());
        queue.pop_front();
        if (next) {
            const size_t removed = next->size();
            queueBytes = (queueBytes >= removed) ? (queueBytes - removed) : 0;
        }
        EventCallback cb = callback;
        lock.unlock();
        if (cb && next) {
            cb(*next);
        }
        lock.lock();
    }
    delivering = false;
    activeDeliveryThread = std::thread::id{};
    lock.unlock();
    cv.notify_all();
}

void CarVhalEventBridge::CallbackSlot::deactivate() {
    std::unique_lock<std::mutex> lock(queueMutex);
    active = false;
    queue.clear();
    queueBytes = 0;
    if (delivering && activeDeliveryThread != std::this_thread::get_id()) {
        // Wait for any in-flight callback execution on another thread to
        // complete without holding a mutex across external callbacks.
        cv.wait(lock, [this]() { return !delivering; });
    }
    callback = nullptr;
}

CarVhalEventBridge::CarVhalEventBridge(SendToGuestCallback sendToGuest)
    : CarVhalEventBridge(
              sendToGuest
                      ? ConditionalSendToGuestCallback(
                                [cb = std::move(sendToGuest)](
                                        std::string_view msg,
                                        const std::function<bool()>&
                                                shouldSend) {
                                    if (!shouldSend || shouldSend()) {
                                        cb(msg);
                                    }
                                })
                      : ConditionalSendToGuestCallback{}) {}

CarVhalEventBridge::CarVhalEventBridge(
        ConditionalSendToGuestCallback sendToGuest)
    : mSendToGuest(std::move(sendToGuest)) {}

void CarVhalEventBridge::onGuestConnectionChanged(bool connected) {
    bool needConfigCmd = false;
    bool needPropertyCmd = false;
    uint64_t expectedGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        const bool wasConnected = mGuestConnected;
        mGuestConnected = connected;
        ++mConnectionGeneration;
        expectedGeneration = mConnectionGeneration;
        // Clear pending origin queues on disconnect or direct session reset,
        // but preserve any transport-accepted client requests observed during
        // the connect transition before this bridge's connection callback ran.
        if (!connected || wasConnected) {
            mPendingConfigOrigins.clear();
            mPendingPropertyOrigins.clear();
        }

        bool hasUninitializedSubscriber = false;
        for (auto& [id, sub] : mSubscribers) {
            if (!sub.initialized) {
                hasUninitializedSubscriber = true;
                sub.minPropertySeq = mNextPropertyRequestSeq + 1;
                // Clear any partial snapshot from a previous VHAL session so
                // the subscriber receives a consistent pair from the new one.
                sub.configSnapshot.reset();
                sub.propertySnapshot.reset();
                clearBufferedPreInitEventsLocked(sub);
                sub.loggedPreInitEviction = false;
            }
        }

        if (connected && hasUninitializedSubscriber) {
            needConfigCmd = true;
            needPropertyCmd = true;
        }
    }

    sendSnapshotCommandsIfNeeded(needConfigCmd, needPropertyCmd,
                                 expectedGeneration);
}

void CarVhalEventBridge::onClientOutboundMessage(
        std::string_view serializedMsg,
        bool transportAccepted) {
    if (serializedMsg.size() >
        static_cast<size_t>(std::numeric_limits<int>::max())) {
        return;
    }
    vhal_proto_ns::EmulatorMessage msg;
    if (!msg.ParseFromArray(serializedMsg.data(),
                            static_cast<int>(serializedMsg.size()))) {
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mGuestConnected && !transportAccepted) {
        return;
    }
    if (msg.msg_type() == vhal_proto_ns::GET_CONFIG_ALL_CMD) {
        pushPendingConfigOriginLocked(RequestOrigin::kClient);
    } else if (msg.msg_type() == vhal_proto_ns::GET_PROPERTY_ALL_CMD) {
        pushPendingPropertyOriginLocked(RequestOrigin::kClient);
    }
}

void CarVhalEventBridge::onGuestMessage(std::string_view serializedMsg) {
    if (serializedMsg.size() >
                static_cast<size_t>(std::numeric_limits<int>::max()) ||
        serializedMsg.size() > kMaxSnapshotBytes) {
        dwarning(
                "CarVhalEventBridge: dropping %zu-byte guest VHAL message "
                "exceeding %zu-byte limit.",
                serializedMsg.size(), kMaxSnapshotBytes);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mGuestConnected && mSubscribers.empty() &&
            mPendingConfigOrigins.empty() && mPendingPropertyOrigins.empty()) {
            return;
        }
    }

    vhal_proto_ns::EmulatorMessage parsed;
    const bool parsedOk = parsed.ParseFromArray(
            serializedMsg.data(), static_cast<int>(serializedMsg.size()));

    std::vector<std::shared_ptr<CallbackSlot>> slotsToFlush;
    bool needConfigCmd = false;
    bool needPropertyCmd = false;
    uint64_t expectedGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        // Receiving data from the guest implies an active guest channel even if
        // the transport does not implement connection callbacks.
        const bool wasConnected = mGuestConnected;
        mGuestConnected = true;

        if (!parsedOk) {
            PayloadPtr sharedPayload;
            for (auto& [id, sub] : mSubscribers) {
                if (sub.initialized) {
                    if (!sharedPayload) {
                        sharedPayload = std::make_shared<const std::string>(
                                serializedMsg);
                    }
                    sub.slot->enqueue(sharedPayload);
                    slotsToFlush.push_back(sub.slot);
                }
            }
        } else {
            switch (parsed.msg_type()) {
                case vhal_proto_ns::GET_CONFIG_ALL_RESP:
                    handleConfigAllRespLocked(serializedMsg, &slotsToFlush);
                    break;
                case vhal_proto_ns::GET_PROPERTY_ALL_RESP:
                    handlePropertyAllRespLocked(parsed, serializedMsg,
                                                &slotsToFlush);
                    break;
                case vhal_proto_ns::SET_PROPERTY_ASYNC:
                    handleAsyncUpdateLocked(serializedMsg, &slotsToFlush);
                    break;
                default:
                    handlePassthroughMessageLocked(serializedMsg,
                                                   &slotsToFlush);
                    break;
            }
        }

        if (!wasConnected) {
            expectedGeneration = mConnectionGeneration;
            needConfigCmd = needsInternalConfigLocked();
            needPropertyCmd = needsInternalPropertyLocked();
        }
    }

    for (const auto& slot : slotsToFlush) {
        slot->flush();
    }
    sendSnapshotCommandsIfNeeded(needConfigCmd, needPropertyCmd,
                                 expectedGeneration);
}

void CarVhalEventBridge::handleConfigAllRespLocked(
        std::string_view serializedMsg,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    bool deliverToInitialized = true;
    if (!mPendingConfigOrigins.empty()) {
        deliverToInitialized =
                (mPendingConfigOrigins.front() == RequestOrigin::kClient);
        mPendingConfigOrigins.pop_front();
    }

    PayloadPtr sharedPayload;
    auto getPayload = [&]() -> const PayloadPtr& {
        if (!sharedPayload) {
            sharedPayload = std::make_shared<const std::string>(serializedMsg);
        }
        return sharedPayload;
    };
    uint64_t arrivalSeq = 0;

    for (auto& [id, sub] : mSubscribers) {
        if (sub.initialized) {
            if (deliverToInitialized) {
                sub.slot->enqueue(getPayload());
                slotsToFlush->push_back(sub.slot);
            }
        } else if (!sub.configSnapshot) {
            sub.configSnapshot = getPayload();
            tryCompleteSnapshotLocked(sub, slotsToFlush);
        } else if (deliverToInitialized) {
            if (arrivalSeq == 0) {
                arrivalSeq = ++mNextPreInitSeq;
            }
            appendBufferedPreInitEventLocked(
                    sub, {getPayload(), false, arrivalSeq});
        }
    }
}

CarVhalEventBridge::AnalyzedPreSnapshotAsync&
CarVhalEventBridge::getOrAnalyzePreSnapshotAsync(
        const PayloadPtr& payload,
        const SnapshotMap& snapshotMap,
        PreSnapshotAnalysisCache* analysisCache) {
    AnalyzedPreSnapshotAsync& entry = (*analysisCache)[payload.get()];
    if (entry.analyzed) {
        return entry;
    }
    entry.analyzed = true;
    entry.keepAlive = payload;
    if (!payload ||
        payload->size() >
                static_cast<size_t>(std::numeric_limits<int>::max()) ||
        !entry.parsed.ParseFromArray(payload->data(),
                                     static_cast<int>(payload->size()))) {
        entry.parsedOk = false;
        return entry;
    }
    entry.parsedOk = true;
    const int valueCount = entry.parsed.value_size();
    entry.valueKeys.reserve(static_cast<size_t>(valueCount));
    entry.coveredBySnapshot.reserve(static_cast<size_t>(valueCount));
    for (int i = 0; i < valueCount; ++i) {
        const auto& val = entry.parsed.value(i);
        entry.valueKeys.push_back(makePropKey(val));
        entry.coveredBySnapshot.push_back(
                isAsyncValueCoveredBySnapshot(val, snapshotMap));
    }
    return entry;
}

void CarVhalEventBridge::filterPreSnapshotBufferedEventsLocked(
        Subscriber& sub,
        bool snapshotOk,
        const SnapshotMap& snapshotMap,
        PreSnapshotAnalysisCache* analysisCache) {
    std::deque<BufferedPreInitEvent> filteredEvents;
    std::set<PropKey> survivedKeys;
    size_t newBufferedBytes = 0;

    for (auto& entry : sub.bufferedEvents) {
        if (!entry.payload) {
            continue;
        }
        if (!entry.needsPreSnapshotFilter || !snapshotOk) {
            entry.needsPreSnapshotFilter = false;
            newBufferedBytes += entry.payload->size();
            filteredEvents.push_back(entry);
            continue;
        }
        AnalyzedPreSnapshotAsync& analyzed = getOrAnalyzePreSnapshotAsync(
                entry.payload, snapshotMap, analysisCache);
        if (!analyzed.parsedOk) {
            entry.needsPreSnapshotFilter = false;
            newBufferedBytes += entry.payload->size();
            filteredEvents.push_back(entry);
            continue;
        }

        const int valueCount = analyzed.parsed.value_size();
        std::vector<int> keptIndices;
        keptIndices.reserve(static_cast<size_t>(valueCount));
        bool forcedByPriorSurvivedKey = false;
        std::set<PropKey> localSurvived;
        for (int i = 0; i < valueCount; ++i) {
            const PropKey& key = analyzed.valueKeys[static_cast<size_t>(i)];
            const bool covered =
                    analyzed.coveredBySnapshot[static_cast<size_t>(i)];
            // Once an earlier update for `key` survives, preserve all
            // subsequent updates for `key` in order (including a revert back to
            // the snapshot value).
            if (!covered || localSurvived.count(key) > 0) {
                keptIndices.push_back(i);
                localSurvived.insert(key);
            } else if (survivedKeys.count(key) > 0) {
                forcedByPriorSurvivedKey = true;
                keptIndices.push_back(i);
                localSurvived.insert(key);
            }
        }
        for (const PropKey& key : localSurvived) {
            survivedKeys.insert(key);
        }

        if (keptIndices.size() == static_cast<size_t>(valueCount)) {
            if (!forcedByPriorSurvivedKey && !analyzed.hasDefaultResult) {
                analyzed.defaultFilteredPayload = entry.payload;
                analyzed.hasDefaultResult = true;
            }
            newBufferedBytes += entry.payload->size();
            filteredEvents.push_back({entry.payload, false, entry.arrivalSeq});
        } else if (keptIndices.empty()) {
            if (!forcedByPriorSurvivedKey && !analyzed.hasDefaultResult) {
                analyzed.defaultFilteredPayload.reset();
                analyzed.hasDefaultResult = true;
            }
        } else if (!forcedByPriorSurvivedKey && analyzed.hasDefaultResult) {
            if (analyzed.defaultFilteredPayload) {
                newBufferedBytes += analyzed.defaultFilteredPayload->size();
                filteredEvents.push_back({analyzed.defaultFilteredPayload,
                                          false, entry.arrivalSeq});
            }
        } else {
            vhal_proto_ns::EmulatorMessage filtered = analyzed.parsed;
            filtered.clear_value();
            for (int idx : keptIndices) {
                *filtered.add_value() = analyzed.parsed.value(idx);
            }
            std::string out;
            if (filtered.SerializeToString(&out)) {
                PayloadPtr outPayload =
                        std::make_shared<const std::string>(std::move(out));
                if (!forcedByPriorSurvivedKey) {
                    analyzed.defaultFilteredPayload = outPayload;
                    analyzed.hasDefaultResult = true;
                }
                newBufferedBytes += outPayload->size();
                filteredEvents.push_back(
                        {std::move(outPayload), false, entry.arrivalSeq});
            }
        }
    }

    for (const auto& ev : filteredEvents) {
        trackBufferedPayloadAddedLocked(ev.payload);
    }
    clearBufferedPreInitEventsLocked(sub);
    sub.bufferedEvents = std::move(filteredEvents);
    sub.bufferedBytes = newBufferedBytes;
}

void CarVhalEventBridge::applyPropertySnapshotLocked(
        Subscriber& sub,
        const PayloadPtr& payload,
        bool snapshotOk,
        const SnapshotMap& snapshotMap,
        PreSnapshotAnalysisCache* analysisCache,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    sub.propertySnapshot = payload;
    if (!sub.bufferedEvents.empty()) {
        filterPreSnapshotBufferedEventsLocked(sub, snapshotOk, snapshotMap,
                                              analysisCache);
    }
    tryCompleteSnapshotLocked(sub, slotsToFlush);
}

void CarVhalEventBridge::handlePropertyAllRespLocked(
        const vhal_proto_ns::EmulatorMessage& parsed,
        std::string_view serializedMsg,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    bool deliverToInitialized = true;
    std::optional<uint64_t> responseSeq;
    if (!mPendingPropertyOrigins.empty()) {
        const PendingPropertyRequest& pending = mPendingPropertyOrigins.front();
        deliverToInitialized = (pending.origin == RequestOrigin::kClient);
        responseSeq = pending.seq;
        mPendingPropertyOrigins.pop_front();
    }

    PayloadPtr sharedPayload;
    auto getPayload = [&]() -> const PayloadPtr& {
        if (!sharedPayload) {
            sharedPayload = std::make_shared<const std::string>(serializedMsg);
        }
        return sharedPayload;
    };

    const bool snapshotOk = !parsed.has_status() ||
                            parsed.status() == vhal_proto_ns::RESULT_OK;
    SnapshotMap snapshotMap;
    bool snapshotMapBuilt = false;
    auto getSnapshotMap = [&]() -> const SnapshotMap& {
        if (snapshotOk && !snapshotMapBuilt) {
            for (int i = 0; i < parsed.value_size(); ++i) {
                const auto& val = parsed.value(i);
                snapshotMap[makePropKey(val)] = &val;
            }
            snapshotMapBuilt = true;
        }
        return snapshotMap;
    };
    PreSnapshotAnalysisCache analysisCache;
    uint64_t arrivalSeq = 0;

    for (auto& [id, sub] : mSubscribers) {
        if (sub.initialized) {
            if (deliverToInitialized) {
                sub.slot->enqueue(getPayload());
                slotsToFlush->push_back(sub.slot);
            }
            continue;
        }
        if (sub.propertySnapshot) {
            if (deliverToInitialized) {
                // Preserve chronological order relative to events already
                // queued in bufferedEvents instead of overwriting
                // propertySnapshot.
                if (arrivalSeq == 0) {
                    arrivalSeq = ++mNextPreInitSeq;
                }
                appendBufferedPreInitEventLocked(
                        sub, {getPayload(), false, arrivalSeq});
            }
            continue;
        }
        if (responseSeq.has_value() && *responseSeq < sub.minPropertySeq) {
            continue;
        }
        const SnapshotMap& mapRef =
                (!sub.bufferedEvents.empty() && snapshotOk) ? getSnapshotMap()
                                                            : snapshotMap;
        applyPropertySnapshotLocked(sub, getPayload(), snapshotOk, mapRef,
                                    &analysisCache, slotsToFlush);
    }

    if (mTotalBufferedPreInitBytes > kMaxTotalBufferedPreInitBytes) {
        evictGlobalPreInitBuffersLocked(0, nullptr);
    }
}

void CarVhalEventBridge::handleAsyncUpdateLocked(
        std::string_view serializedMsg,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    PayloadPtr sharedPayload;
    auto getPayload = [&]() -> const PayloadPtr& {
        if (!sharedPayload) {
            sharedPayload = std::make_shared<const std::string>(serializedMsg);
        }
        return sharedPayload;
    };
    uint64_t arrivalSeq = 0;

    for (auto& [id, sub] : mSubscribers) {
        if (sub.initialized) {
            sub.slot->enqueue(getPayload());
            slotsToFlush->push_back(sub.slot);
        } else {
            if (arrivalSeq == 0) {
                arrivalSeq = ++mNextPreInitSeq;
            }
            appendBufferedPreInitEventLocked(
                    sub, {getPayload(), !sub.propertySnapshot, arrivalSeq});
        }
    }
}

void CarVhalEventBridge::handlePassthroughMessageLocked(
        std::string_view serializedMsg,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    PayloadPtr sharedPayload;
    auto getPayload = [&]() -> const PayloadPtr& {
        if (!sharedPayload) {
            sharedPayload = std::make_shared<const std::string>(serializedMsg);
        }
        return sharedPayload;
    };
    uint64_t arrivalSeq = 0;

    for (auto& [id, sub] : mSubscribers) {
        if (sub.initialized) {
            sub.slot->enqueue(getPayload());
            slotsToFlush->push_back(sub.slot);
        } else {
            if (arrivalSeq == 0) {
                arrivalSeq = ++mNextPreInitSeq;
            }
            appendBufferedPreInitEventLocked(
                    sub, {getPayload(), false, arrivalSeq});
        }
    }
}

void CarVhalEventBridge::trackBufferedPayloadAddedLocked(
        const PayloadPtr& payload) {
    if (!payload) {
        return;
    }
    size_t& count = mBufferedPayloadRefCounts[payload.get()];
    if (count == 0) {
        mTotalBufferedPreInitBytes += payload->size();
    }
    ++count;
}

void CarVhalEventBridge::trackBufferedPayloadRemovedLocked(
        const PayloadPtr& payload) {
    if (!payload) {
        return;
    }
    auto it = mBufferedPayloadRefCounts.find(payload.get());
    if (it == mBufferedPayloadRefCounts.end()) {
        return;
    }
    if (it->second <= 1) {
        const size_t removed = payload->size();
        mTotalBufferedPreInitBytes = (mTotalBufferedPreInitBytes >= removed)
                                             ? (mTotalBufferedPreInitBytes -
                                                removed)
                                             : 0;
        mBufferedPayloadRefCounts.erase(it);
    } else {
        --it->second;
    }
}

void CarVhalEventBridge::popFrontBufferedPreInitEventLocked(Subscriber& sub) {
    if (sub.bufferedEvents.empty()) {
        return;
    }
    PayloadPtr frontPayload = std::move(sub.bufferedEvents.front().payload);
    const size_t removed = frontPayload ? frontPayload->size() : 0;
    sub.bufferedBytes =
            (sub.bufferedBytes >= removed) ? (sub.bufferedBytes - removed) : 0;
    sub.bufferedEvents.pop_front();
    trackBufferedPayloadRemovedLocked(frontPayload);
}

void CarVhalEventBridge::clearBufferedPreInitEventsLocked(Subscriber& sub) {
    for (auto& ev : sub.bufferedEvents) {
        trackBufferedPayloadRemovedLocked(ev.payload);
    }
    sub.bufferedEvents.clear();
    sub.bufferedBytes = 0;
}

void CarVhalEventBridge::evictSubscriberPreInitBuffersLocked(
        Subscriber& sub,
        size_t incomingBytes) {
    size_t evictedCount = 0;
    while (!sub.bufferedEvents.empty() &&
           (sub.bufferedEvents.size() >= kMaxBufferedPreInitMessages ||
            sub.bufferedBytes + incomingBytes > kMaxBufferedPreInitBytes)) {
        popFrontBufferedPreInitEventLocked(sub);
        ++evictedCount;
    }
    if (evictedCount > 0 && !sub.loggedPreInitEviction) {
        sub.loggedPreInitEviction = true;
        dwarning(
                "CarVhalEventBridge: pre-init buffer limit reached "
                "(max %zu msgs / %zu bytes) before initial VHAL snapshot "
                "completed; evicting oldest buffered messages.",
                kMaxBufferedPreInitMessages, kMaxBufferedPreInitBytes);
    }
}

void CarVhalEventBridge::evictGlobalPreInitBuffersLocked(
        size_t incomingBytes,
        const PayloadPtr& incomingPayload) {
    size_t effectiveIncoming = incomingBytes;
    if (incomingPayload &&
        mBufferedPayloadRefCounts.count(incomingPayload.get()) > 0) {
        // Shared immutable payload is already accounted for in
        // mTotalBufferedPreInitBytes.
        effectiveIncoming = 0;
    }
    while (mTotalBufferedPreInitBytes + effectiveIncoming >
           kMaxTotalBufferedPreInitBytes) {
        Subscriber* oldestSub = nullptr;
        uint64_t oldestSeq = 0;
        for (auto& [id, candidate] : mSubscribers) {
            if (!candidate.bufferedEvents.empty() &&
                (oldestSub == nullptr ||
                 candidate.bufferedEvents.front().arrivalSeq < oldestSeq)) {
                oldestSeq = candidate.bufferedEvents.front().arrivalSeq;
                oldestSub = &candidate;
            }
        }
        if (oldestSub == nullptr) {
            break;
        }
        popFrontBufferedPreInitEventLocked(*oldestSub);
        if (!oldestSub->loggedPreInitEviction) {
            oldestSub->loggedPreInitEviction = true;
            dwarning(
                    "CarVhalEventBridge: global pre-init buffer limit reached "
                    "(max %zu total bytes across subscribers) before initial "
                    "VHAL snapshot completed; evicting oldest buffered "
                    "messages.",
                    kMaxTotalBufferedPreInitBytes);
        }
    }
}

void CarVhalEventBridge::appendBufferedPreInitEventLocked(
        Subscriber& sub,
        BufferedPreInitEvent event) {
    if (!event.payload) {
        return;
    }
    const size_t bytes = event.payload->size();
    if (bytes > kMaxBufferedPreInitBytes ||
        bytes > kMaxTotalBufferedPreInitBytes) {
        if (!sub.loggedPreInitEviction) {
            sub.loggedPreInitEviction = true;
            dwarning(
                    "CarVhalEventBridge: dropping %zu-byte pre-init VHAL "
                    "message exceeding %zu-byte buffer limit before initial "
                    "snapshot completed.",
                    bytes, kMaxBufferedPreInitBytes);
        }
        return;
    }
    evictSubscriberPreInitBuffersLocked(sub, bytes);
    evictGlobalPreInitBuffersLocked(bytes, event.payload);
    trackBufferedPayloadAddedLocked(event.payload);
    sub.bufferedBytes += bytes;
    sub.bufferedEvents.push_back(std::move(event));
}

void CarVhalEventBridge::pushPendingConfigOriginLocked(RequestOrigin origin) {
    if (mPendingConfigOrigins.size() >= kMaxPendingOriginEntries) {
        mPendingConfigOrigins.pop_front();
    }
    mPendingConfigOrigins.push_back(origin);
}

void CarVhalEventBridge::pushPendingPropertyOriginLocked(RequestOrigin origin) {
    if (mPendingPropertyOrigins.size() >= kMaxPendingOriginEntries) {
        mPendingPropertyOrigins.pop_front();
    }
    mPendingPropertyOrigins.push_back({origin, ++mNextPropertyRequestSeq});
}

CarVhalEventBridge::SubscriptionId CarVhalEventBridge::subscribe(
        EventCallback callback) {
    SubscriptionId id = kInvalidSubscriptionId;
    bool needConfigCmd = false;
    bool needPropertyCmd = false;
    uint64_t expectedGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mSubscribers.size() >= kMaxSubscribers) {
            dwarning(
                    "CarVhalEventBridge: maximum concurrent subscriber limit "
                    "(%zu) reached; rejecting new subscription.",
                    kMaxSubscribers);
            return kInvalidSubscriptionId;
        }
        id = ++mNextId;
        if (id == kInvalidSubscriptionId) {
            id = ++mNextId;
        }
        Subscriber sub;
        sub.slot = std::make_shared<CallbackSlot>(std::move(callback));
        sub.minPropertySeq = mNextPropertyRequestSeq + 1;
        mSubscribers.emplace(id, std::move(sub));

        if (mGuestConnected) {
            expectedGeneration = mConnectionGeneration;
            needConfigCmd = needsInternalConfigLocked();
            needPropertyCmd = needsInternalPropertyLocked();
        }
    }

    sendSnapshotCommandsIfNeeded(needConfigCmd, needPropertyCmd,
                                 expectedGeneration);
    return id;
}

void CarVhalEventBridge::unsubscribe(SubscriptionId id) {
    std::shared_ptr<CallbackSlot> slot;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto it = mSubscribers.find(id);
        if (it == mSubscribers.end()) {
            return;
        }
        clearBufferedPreInitEventsLocked(it->second);
        slot = std::move(it->second.slot);
        mSubscribers.erase(it);
    }
    if (slot != nullptr) {
        slot->deactivate();
    }
}

bool CarVhalEventBridge::needsInternalConfigLocked() const {
    if (std::find(mPendingConfigOrigins.begin(), mPendingConfigOrigins.end(),
                  RequestOrigin::kInternal) != mPendingConfigOrigins.end()) {
        return false;
    }
    for (const auto& [id, sub] : mSubscribers) {
        if (!sub.initialized && !sub.configSnapshot) {
            return true;
        }
    }
    return false;
}

bool CarVhalEventBridge::needsInternalPropertyLocked() const {
    bool hasPendingSubscriber = false;
    uint64_t maxRequiredSeq = 0;
    for (const auto& [id, sub] : mSubscribers) {
        if (!sub.initialized && !sub.propertySnapshot) {
            hasPendingSubscriber = true;
            maxRequiredSeq = std::max(maxRequiredSeq, sub.minPropertySeq);
        }
    }
    if (!hasPendingSubscriber) {
        return false;
    }
    for (const auto& pending : mPendingPropertyOrigins) {
        if (pending.origin == RequestOrigin::kInternal &&
            pending.seq >= maxRequiredSeq) {
            return false;
        }
    }
    return true;
}

void CarVhalEventBridge::sendSnapshotCommandsIfNeeded(
        bool needConfigCmd,
        bool needPropertyCmd,
        uint64_t expectedGeneration) {
    if (needConfigCmd) {
        sendCommandToGuest(vhal_proto_ns::GET_CONFIG_ALL_CMD,
                           expectedGeneration);
    }
    if (needPropertyCmd) {
        sendCommandToGuest(vhal_proto_ns::GET_PROPERTY_ALL_CMD,
                           expectedGeneration);
    }
}

void CarVhalEventBridge::sendCommandToGuest(
        vhal_proto_ns::MsgType msgType,
        uint64_t expectedGeneration) {
    if (!mSendToGuest) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mGuestConnected || mConnectionGeneration != expectedGeneration) {
            return;
        }
    }
    vhal_proto_ns::EmulatorMessage cmd;
    cmd.set_msg_type(msgType);
    cmd.set_status(vhal_proto_ns::RESULT_OK);
    std::string serialized;
    if (cmd.SerializeToString(&serialized)) {
        mSendToGuest(serialized, [this, msgType, expectedGeneration]() {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mGuestConnected ||
                mConnectionGeneration != expectedGeneration) {
                return false;
            }
            if (msgType == vhal_proto_ns::GET_CONFIG_ALL_CMD) {
                if (!needsInternalConfigLocked()) {
                    return false;
                }
                pushPendingConfigOriginLocked(RequestOrigin::kInternal);
                return true;
            }
            if (msgType == vhal_proto_ns::GET_PROPERTY_ALL_CMD) {
                if (!needsInternalPropertyLocked()) {
                    return false;
                }
                pushPendingPropertyOriginLocked(RequestOrigin::kInternal);
                return true;
            }
            return true;
        });
    }
}

void CarVhalEventBridge::tryCompleteSnapshotLocked(
        Subscriber& sub,
        std::vector<std::shared_ptr<CallbackSlot>>* slotsToFlush) {
    if (!sub.configSnapshot || !sub.propertySnapshot) {
        return;
    }
    sub.slot->enqueue(std::move(sub.configSnapshot));
    sub.slot->enqueue(std::move(sub.propertySnapshot));
    for (auto& ev : sub.bufferedEvents) {
        PayloadPtr payload = std::move(ev.payload);
        trackBufferedPayloadRemovedLocked(payload);
        sub.slot->enqueue(std::move(payload));
    }
    sub.bufferedEvents.clear();
    sub.bufferedBytes = 0;
    sub.initialized = true;
    slotsToFlush->push_back(sub.slot);
}

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
