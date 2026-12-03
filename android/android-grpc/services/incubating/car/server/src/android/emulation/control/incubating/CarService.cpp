// Copyright (C) 2022 The Android Open Source Project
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

#include "android/emulation/control/incubating/CarService.h"

#include <grpcpp/grpcpp.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

#include "android/console.h"
#include "android/emulation/control/car_data_agent.h"
#include "android/emulation/control/incubating/CarVhalEventBridge.h"
#include "android/grpc/utils/SimpleAsyncGrpc.h"
#include "android/utils/debug.h"
#include "car_service.grpc.pb.h"
#include "car_service.pb.h"
#include "host-common/FeatureControl.h"
#include "host-common/VmLock.h"
#include "host-common/feature_control.h"

#define D(...) VERBOSE_PRINT(car, __VA_ARGS__)

namespace android {
namespace emulation {
namespace control {
namespace incubating {

namespace {

// qemud:car host->guest framing uses a 4-byte ASCII hex length header
// (FRAME_HEADER_SIZE == 4), which encodes payload sizes up to 0xFFFF bytes.
constexpr size_t kMaxOutboundQemudFrameBytes = 0xFFFF;

class ImmediateFinishReadReactor final
    : public ::grpc::ServerReadReactor<CarEvent> {
public:
    explicit ImmediateFinishReadReactor(::grpc::Status status) {
        Finish(std::move(status));
    }

    void OnDone() override { delete this; }
};

class CarEventReadReactor final : public ::grpc::ServerReadReactor<CarEvent> {
public:
    using ReadHandler = std::function<::grpc::Status(const CarEvent&)>;

    explicit CarEventReadReactor(ReadHandler handler)
        : mHandler(std::move(handler)) {
        StartRead(&mIncoming);
    }

    void OnReadDone(bool ok) override {
        if (!ok) {
            finishOnce(::grpc::Status::OK);
            return;
        }
        ::grpc::Status status = mHandler(mIncoming);
        if (!status.ok()) {
            finishOnce(std::move(status));
            return;
        }
        StartRead(&mIncoming);
    }

    void OnCancel() override { finishOnce(::grpc::Status::CANCELLED); }

    void OnDone() override { delete this; }

private:
    void finishOnce(::grpc::Status status) {
        if (!mFinished.exchange(true)) {
            Finish(std::move(status));
        }
    }

    ReadHandler mHandler;
    CarEvent mIncoming;
    std::atomic<bool> mFinished{false};
};

class CarEventStream final : public SimpleServerWriter<CarEvent> {
public:
    explicit CarEventStream(CarVhalEventBridge* bridge) : mBridge(bridge) {
        mSubscriptionId = mBridge->subscribe(
                [this](std::string_view serializedMsg) {
                    CarEvent event;
                    event.set_data(serializedMsg.data(), serializedMsg.size());
                    Write(event);
                });
        if (mSubscriptionId == CarVhalEventBridge::kInvalidSubscriptionId) {
            mUnsubscribed.store(true);
            CloseWriter();
            finishOnce(::grpc::Status(
                    ::grpc::StatusCode::RESOURCE_EXHAUSTED,
                    "Too many concurrent CarService event subscribers"));
        }
    }

    ~CarEventStream() override { unsubscribe(); }

    void OnCancel() override {
        unsubscribe();
        CloseWriter();
        finishOnce(::grpc::Status::CANCELLED);
    }

    void OnDone() override {
        unsubscribe();
        CloseWriter();
        delete this;
    }

private:
    void finishOnce(::grpc::Status status) {
        if (!mFinished.exchange(true)) {
            Finish(std::move(status));
        }
    }

    void unsubscribe() {
        if (!mUnsubscribed.exchange(true) && mBridge != nullptr &&
            mSubscriptionId != CarVhalEventBridge::kInvalidSubscriptionId) {
            mBridge->unsubscribe(mSubscriptionId);
        }
    }

    CarVhalEventBridge* mBridge = nullptr;
    CarVhalEventBridge::SubscriptionId mSubscriptionId =
            CarVhalEventBridge::kInvalidSubscriptionId;
    std::atomic<bool> mUnsubscribed{false};
    std::atomic<bool> mFinished{false};
};

class CarImpl final : public CarService::WithCallbackMethod_sendCarEvents<
                              CarService::WithCallbackMethod_receiveCarEvents<
                                      CarService::Service>> {
public:
    explicit CarImpl(const QCarDataAgent* carDataAgent)
        : mCarDataAgent(carDataAgent),
          mBridge([this](std::string_view serializedMsg,
                         const std::function<bool()>& shouldSend) {
              sendToGuest(serializedMsg, shouldSend,
                          /*isInternalBridgeSend=*/true);
          }) {
        if (mCarDataAgent != nullptr) {
            if (mCarDataAgent->setCarCallback != nullptr) {
                mCarDataAgent->setCarCallback(&CarImpl::carCallback, this);
            }
            if (mCarDataAgent->registerCarSendCallback != nullptr) {
                mCarDataAgent->registerCarSendCallback(
                        &CarImpl::carSendCallback, this);
                mHasSendObserver = true;
            }
            if (mCarDataAgent->registerCarConnectionCallback != nullptr) {
                mCarDataAgent->registerCarConnectionCallback(
                        &CarImpl::carConnectionCallback, this);
            } else {
                // Fallback for test doubles or legacy agents without
                // registerCarConnectionCallback (production
                // qemu-car-data-agent-impl always populates connection hooks).
                // Assumes the backend is already connected when subscribers
                // attach.
                mBridge.onGuestConnectionChanged(true);
            }
        }
    }

    ~CarImpl() override {
        if (mCarDataAgent != nullptr) {
            if (mCarDataAgent->unregisterCarConnectionCallback != nullptr) {
                mCarDataAgent->unregisterCarConnectionCallback(
                        &CarImpl::carConnectionCallback, this);
            }
            if (mCarDataAgent->unregisterCarSendCallback != nullptr) {
                mCarDataAgent->unregisterCarSendCallback(
                        &CarImpl::carSendCallback, this);
            }
            if (mCarDataAgent->unregisterCarCallback != nullptr) {
                mCarDataAgent->unregisterCarCallback(&CarImpl::carCallback,
                                                     this);
            }
        }
    }

    ::grpc::Status sendCarEvent(
            ::grpc::ServerContext* /*context*/,
            const ::android::emulation::control::incubating::CarEvent* request,
            ::google::protobuf::Empty* /*response*/) override {
        return dispatchClientEvent(std::string_view(request->data().data(),
                                                    request->data().size()));
    }

    ::grpc::ServerReadReactor<CarEvent>* sendCarEvents(
            ::grpc::CallbackServerContext* /*context*/,
            ::google::protobuf::Empty* /*response*/) override {
        if (mCarDataAgent == nullptr || mCarDataAgent->sendCarData == nullptr) {
            D("sendCarData not implemented; rejecting sendCarEvents stream");
            return new ImmediateFinishReadReactor(::grpc::Status(
                    ::grpc::StatusCode::UNIMPLEMENTED,
                    "Car data agent sendCarData is not implemented"));
        }
        return new CarEventReadReactor([this](const CarEvent& request) {
            return dispatchClientEvent(std::string_view(request.data().data(),
                                                        request.data().size()));
        });
    }

    ::grpc::ServerWriteReactor<CarEvent>* receiveCarEvents(
            ::grpc::CallbackServerContext* /*context*/,
            const ::google::protobuf::Empty* /*request*/) override {
        return new CarEventStream(&mBridge);
    }

private:
    class ScopedSuppressSendObserver {
    public:
        explicit ScopedSuppressSendObserver(const CarImpl* target)
            : mPrev(sSuppressedInstance) {
            sSuppressedInstance = target;
        }
        ~ScopedSuppressSendObserver() { sSuppressedInstance = mPrev; }
        ScopedSuppressSendObserver(const ScopedSuppressSendObserver&) = delete;
        ScopedSuppressSendObserver& operator=(
                const ScopedSuppressSendObserver&) = delete;

        static bool isSuppressed(const CarImpl* target) {
            return sSuppressedInstance == target;
        }

    private:
        const CarImpl* mPrev;
        static thread_local const CarImpl* sSuppressedInstance;
    };

    ::grpc::Status dispatchClientEvent(std::string_view payload) {
        if (mCarDataAgent == nullptr || mCarDataAgent->sendCarData == nullptr) {
            D("sendCarData not implemented; dropping %zu-byte outbound CarEvent",
              payload.size());
            return ::grpc::Status(
                    ::grpc::StatusCode::UNIMPLEMENTED,
                    "Car data agent sendCarData is not implemented");
        }
        if (payload.empty() || payload.size() > kMaxOutboundQemudFrameBytes) {
            D("rejecting invalid %zu-byte outbound CarEvent (must be 1..%zu)",
              payload.size(), kMaxOutboundQemudFrameBytes);
            return ::grpc::Status(
                    ::grpc::StatusCode::INVALID_ARGUMENT,
                    "CarEvent payload must be between 1 and 65535 bytes");
        }
        // When QCarDataAgent provides an outbound send observer, carSendCallback
        // records every non-internal send (both gRPC and non-gRPC callers such
        // as CarDataPage / VhalTable) under VmLock right before wire dispatch.
        // Fall back to explicit tracking for agents without
        // registerCarSendCallback.
        if (mHasSendObserver) {
            sendToGuest(payload, {}, /*isInternalBridgeSend=*/false);
        } else {
            sendToGuest(
                    payload,
                    [this, payload]() {
                        mBridge.onClientOutboundMessage(payload);
                        return true;
                    },
                    /*isInternalBridgeSend=*/false);
        }
        return ::grpc::Status::OK;
    }

    bool sendToGuest(std::string_view payload,
                     const std::function<bool()>& shouldSend,
                     bool isInternalBridgeSend) {
        if (mCarDataAgent == nullptr || mCarDataAgent->sendCarData == nullptr) {
            D("sendCarData unavailable; cannot forward %zu-byte VHAL message",
              payload.size());
            return false;
        }
        if (payload.empty() || payload.size() > kMaxOutboundQemudFrameBytes) {
            D("dropping invalid %zu-byte outbound VHAL message (must be "
              "1..%zu)",
              payload.size(), kMaxOutboundQemudFrameBytes);
            return false;
        }
        android::RecursiveScopedVmLockIfInstance vmlock;
        if (shouldSend && !shouldSend()) {
            return false;
        }
        std::optional<ScopedSuppressSendObserver> suppressGuard;
        if (isInternalBridgeSend) {
            suppressGuard.emplace(this);
        }
        mCarDataAgent->sendCarData(payload.data(),
                                   static_cast<int>(payload.size()));
        return true;
    }

    static void carCallback(const char* msg, int len, void* context) {
        if (context == nullptr || msg == nullptr || len < 0) {
            return;
        }
        auto* self = static_cast<CarImpl*>(context);
        self->mBridge.onGuestMessage(
                std::string_view(msg, static_cast<size_t>(len)));
    }

    static void carSendCallback(const char* msg, int len, void* context) {
        if (context == nullptr || msg == nullptr || len < 0) {
            return;
        }
        auto* self = static_cast<CarImpl*>(context);
        if (ScopedSuppressSendObserver::isSuppressed(self)) {
            return;
        }
        self->mBridge.onClientOutboundMessage(
                std::string_view(msg, static_cast<size_t>(len)),
                /*transportAccepted=*/true);
    }

    static void carConnectionCallback(bool connected, void* context) {
        if (context == nullptr) {
            return;
        }
        auto* self = static_cast<CarImpl*>(context);
        self->mBridge.onGuestConnectionChanged(connected);
    }

    const QCarDataAgent* mCarDataAgent;
    bool mHasSendObserver = false;
    CarVhalEventBridge mBridge;
};

thread_local const CarImpl*
        CarImpl::ScopedSuppressSendObserver::sSuppressedInstance = nullptr;

}  // namespace

grpc::Service* getCarServiceWithAgent(const QCarDataAgent* carDataAgent) {
    if (carDataAgent == nullptr) {
        return nullptr;
    }
    return new CarImpl(carDataAgent);
}

grpc::Service* getCarService(const AndroidConsoleAgents* agents) {
    if (agents != nullptr && feature_is_enabled(kFeature_CarVHalTable)) {
        return getCarServiceWithAgent(agents->car);
    }
    return nullptr;
}

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
