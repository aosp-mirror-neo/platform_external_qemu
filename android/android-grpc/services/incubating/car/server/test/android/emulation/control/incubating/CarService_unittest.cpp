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

#include "android/emulation/control/incubating/CarService.h"
#include "android/emulation/control/incubating/CarVhalEventBridge.h"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "android/emulation/control/car_data_agent.h"
#include "car_service.grpc.pb.h"
#include "car_service.pb.h"
#include "google/protobuf/empty.pb.h"
#include "google/protobuf/unknown_field_set.h"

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
namespace {

using ::emulator::EmulatorMessage;
using ::emulator::MsgType;
using ::emulator::Status;

EmulatorMessage parseEmulatorMessage(std::string_view bytes) {
    EmulatorMessage msg;
    EXPECT_TRUE(
            msg.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
    return msg;
}

std::string serializeConfigAllResp(const std::vector<int32_t>& propIds) {
    EmulatorMessage resp;
    resp.set_msg_type(MsgType::GET_CONFIG_ALL_RESP);
    resp.set_status(Status::RESULT_OK);
    for (int32_t propId : propIds) {
        resp.add_config()->set_prop(propId);
    }
    std::string out;
    EXPECT_TRUE(resp.SerializeToString(&out));
    return out;
}

std::string serializePropertyAllResp(
        const std::vector<std::tuple<int32_t, int32_t, int64_t>>& props) {
    EmulatorMessage resp;
    resp.set_msg_type(MsgType::GET_PROPERTY_ALL_RESP);
    resp.set_status(Status::RESULT_OK);
    for (const auto& [propId, intVal, ts] : props) {
        auto* val = resp.add_value();
        val->set_prop(propId);
        val->set_area_id(0);
        val->add_int32_values(intVal);
        val->set_timestamp(ts);
    }
    std::string out;
    EXPECT_TRUE(resp.SerializeToString(&out));
    return out;
}

std::string serializeAsyncUpdate(int32_t propId,
                                 int32_t intVal,
                                 int64_t ts = 0) {
    EmulatorMessage msg;
    msg.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
    msg.set_status(Status::RESULT_OK);
    auto* val = msg.add_value();
    val->set_prop(propId);
    val->set_area_id(0);
    val->add_int32_values(intVal);
    if (ts > 0) {
        val->set_timestamp(ts);
    }
    std::string out;
    EXPECT_TRUE(msg.SerializeToString(&out));
    return out;
}

class FakeCarDataBackend {
public:
    FakeCarDataBackend() {
        sInstance = this;
        mAgent = QCarDataAgent{
                .setCarCallback = &FakeCarDataBackend::setCarCallback,
                .sendCarData = &FakeCarDataBackend::sendCarData,
                .unregisterCarCallback =
                        &FakeCarDataBackend::unregisterCarCallback,
                .registerCarConnectionCallback =
                        &FakeCarDataBackend::registerCarConnectionCallback,
                .unregisterCarConnectionCallback =
                        &FakeCarDataBackend::unregisterCarConnectionCallback,
                .registerCarSendCallback =
                        &FakeCarDataBackend::registerCarSendCallback,
                .unregisterCarSendCallback =
                        &FakeCarDataBackend::unregisterCarSendCallback,
        };
    }

    ~FakeCarDataBackend() {
        if (sInstance == this) {
            sInstance = nullptr;
        }
    }

    const QCarDataAgent* agent() const { return &mAgent; }

    void setAutoRespond(bool enabled) {
        std::lock_guard<std::mutex> lock(mMutex);
        mAutoRespond = enabled;
    }

    void setSnapshotData(
            std::vector<int32_t> configPropIds,
            std::vector<std::tuple<int32_t, int32_t, int64_t>> propValues) {
        std::lock_guard<std::mutex> lock(mMutex);
        mConfigPropIds = std::move(configPropIds);
        mPropValues = std::move(propValues);
    }

    void setGuestConnected(bool connected) {
        car_connection_callback_t cb = nullptr;
        void* ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mConnected = connected;
            cb = mConnCb;
            ctx = mConnCtx;
        }
        if (cb != nullptr) {
            cb(connected, ctx);
        }
    }

    void sendFromGuest(std::string_view payload) {
        car_callback_t cb = nullptr;
        void* ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            cb = mDataCb;
            ctx = mDataCtx;
        }
        if (cb != nullptr) {
            cb(payload.data(), static_cast<int>(payload.size()), ctx);
        }
    }

    bool waitForSentCommandCount(size_t count) {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, std::chrono::seconds(2), [this, count]() {
            return mSentCmds.size() >= count;
        });
    }

    std::vector<MsgType> sentCommands() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mSentCmds;
    }

private:
    static void setCarCallback(car_callback_t cb, void* ctx) {
        std::lock_guard<std::mutex> lock(sInstance->mMutex);
        sInstance->mDataCb = cb;
        sInstance->mDataCtx = ctx;
    }

    static void unregisterCarCallback(car_callback_t cb, void* ctx) {
        std::lock_guard<std::mutex> lock(sInstance->mMutex);
        if (sInstance->mDataCb == cb &&
            (ctx == nullptr || sInstance->mDataCtx == ctx)) {
            sInstance->mDataCb = nullptr;
            sInstance->mDataCtx = nullptr;
        }
    }

    static void registerCarConnectionCallback(car_connection_callback_t cb,
                                              void* ctx) {
        bool alreadyConnected = false;
        {
            std::lock_guard<std::mutex> lock(sInstance->mMutex);
            sInstance->mConnCb = cb;
            sInstance->mConnCtx = ctx;
            alreadyConnected = sInstance->mConnected;
        }
        if (alreadyConnected && cb != nullptr) {
            cb(true, ctx);
        }
    }

    static void unregisterCarConnectionCallback(car_connection_callback_t cb,
                                                void* ctx) {
        std::lock_guard<std::mutex> lock(sInstance->mMutex);
        if (sInstance->mConnCb == cb &&
            (ctx == nullptr || sInstance->mConnCtx == ctx)) {
            sInstance->mConnCb = nullptr;
            sInstance->mConnCtx = nullptr;
        }
    }

    static void registerCarSendCallback(car_callback_t cb, void* ctx) {
        std::lock_guard<std::mutex> lock(sInstance->mMutex);
        sInstance->mSendCb = cb;
        sInstance->mSendCtx = ctx;
    }

    static void unregisterCarSendCallback(car_callback_t cb, void* ctx) {
        std::lock_guard<std::mutex> lock(sInstance->mMutex);
        if (sInstance->mSendCb == cb &&
            (ctx == nullptr || sInstance->mSendCtx == ctx)) {
            sInstance->mSendCb = nullptr;
            sInstance->mSendCtx = nullptr;
        }
    }

    static void sendCarData(const char* msg, int len) {
        EmulatorMessage parsed;
        if (!parsed.ParseFromArray(msg, len)) {
            return;
        }
        car_callback_t sendCb = nullptr;
        void* sendCtx = nullptr;
        bool autoRespond = false;
        std::string autoResp;
        {
            std::lock_guard<std::mutex> lock(sInstance->mMutex);
            if (!sInstance->mConnected) {
                return;
            }
            sendCb = sInstance->mSendCb;
            sendCtx = sInstance->mSendCtx;
            autoRespond = sInstance->mAutoRespond;
            if (autoRespond) {
                if (parsed.msg_type() == MsgType::GET_CONFIG_ALL_CMD) {
                    autoResp = serializeConfigAllResp(sInstance->mConfigPropIds);
                } else if (parsed.msg_type() == MsgType::GET_PROPERTY_ALL_CMD) {
                    autoResp = serializePropertyAllResp(sInstance->mPropValues);
                }
            }
        }
        if (sendCb != nullptr) {
            sendCb(msg, len, sendCtx);
        }
        {
            std::lock_guard<std::mutex> lock(sInstance->mMutex);
            sInstance->mSentCmds.push_back(parsed.msg_type());
        }
        sInstance->mCv.notify_all();

        if (autoRespond && !autoResp.empty()) {
            sInstance->sendFromGuest(autoResp);
        }
    }

    static FakeCarDataBackend* sInstance;

    QCarDataAgent mAgent{};
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    bool mConnected = false;
    bool mAutoRespond = false;
    car_callback_t mDataCb = nullptr;
    void* mDataCtx = nullptr;
    car_connection_callback_t mConnCb = nullptr;
    void* mConnCtx = nullptr;
    car_callback_t mSendCb = nullptr;
    void* mSendCtx = nullptr;
    std::vector<MsgType> mSentCmds;
    std::vector<int32_t> mConfigPropIds{0x11200407, 0x11400100};
    std::vector<std::tuple<int32_t, int32_t, int64_t>> mPropValues{
            {0x11200407, 1, 1000},
            {0x11400100, 42, 1000},
    };
};

FakeCarDataBackend* FakeCarDataBackend::sInstance = nullptr;

TEST(CarServiceTest, ReceiveCarEventsEmitsInitialConfigsAndPropertiesFirst) {
    FakeCarDataBackend backend;
    backend.setAutoRespond(true);
    backend.setGuestConnected(true);

    std::unique_ptr<grpc::Service> service(
            getCarServiceWithAgent(backend.agent()));
    ASSERT_NE(service, nullptr);

    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);

    auto stub = CarService::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));

    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() +
                     std::chrono::seconds(5));
    google::protobuf::Empty req;
    auto reader = stub->receiveCarEvents(&ctx, req);

    CarEvent ev1;
    ASSERT_TRUE(reader->Read(&ev1));
    EmulatorMessage msg1 = parseEmulatorMessage(ev1.data());
    EXPECT_EQ(msg1.msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    ASSERT_EQ(msg1.config_size(), 2);
    EXPECT_EQ(msg1.config(0).prop(), 0x11200407);
    EXPECT_EQ(msg1.config(1).prop(), 0x11400100);

    CarEvent ev2;
    ASSERT_TRUE(reader->Read(&ev2));
    EmulatorMessage msg2 = parseEmulatorMessage(ev2.data());
    EXPECT_EQ(msg2.msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    ASSERT_EQ(msg2.value_size(), 2);
    EXPECT_EQ(msg2.value(0).prop(), 0x11200407);
    EXPECT_EQ(msg2.value(0).int32_values(0), 1);

    // Subsequent incremental updates arrive after the initial snapshot.
    backend.sendFromGuest(serializeAsyncUpdate(0x11200407, 0, 2000));
    CarEvent ev3;
    ASSERT_TRUE(reader->Read(&ev3));
    EmulatorMessage msg3 = parseEmulatorMessage(ev3.data());
    EXPECT_EQ(msg3.msg_type(), MsgType::SET_PROPERTY_ASYNC);
    ASSERT_EQ(msg3.value_size(), 1);
    EXPECT_EQ(msg3.value(0).int32_values(0), 0);

    ctx.TryCancel();
    server->Shutdown();
}

TEST(CarServiceTest,
     OrdersSnapshotBeforeConcurrentUpdatesWithoutStaleOverwrite) {
    std::vector<MsgType> sentCmds;
    CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
        sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
    });
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto subId = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });
    ASSERT_EQ(sentCmds.size(), 2u);
    EXPECT_EQ(sentCmds[0], MsgType::GET_CONFIG_ALL_CMD);
    EXPECT_EQ(sentCmds[1], MsgType::GET_PROPERTY_ALL_CMD);

    // 1) Boot/early async update already matching the upcoming snapshot (ts=100).
    bridge.onGuestMessage(serializeAsyncUpdate(0x11200407, 1, 100));
    // 2) Concurrent binder async update (timestamp=0) with a newer value (99)
    //    that raced ahead of GET_PROPERTY_ALL_RESP (which still had 42).
    bridge.onGuestMessage(serializeAsyncUpdate(0x11400100, 99, 0));
    EXPECT_TRUE(received.empty());

    // 3) GET_PROPERTY_ALL_RESP arrives BEFORE GET_CONFIG_ALL_RESP.
    bridge.onGuestMessage(serializePropertyAllResp({
            {0x11200407, 1, 100},
            {0x11400100, 42, 100},
    }));
    EXPECT_TRUE(received.empty());

    // 4) Another async update arrives while still waiting for GET_CONFIG_ALL_RESP.
    bridge.onGuestMessage(serializeAsyncUpdate(0x11200407, 2, 200));
    EXPECT_TRUE(received.empty());

    // 5) GET_CONFIG_ALL_RESP arrives: flushes strictly ordered stream!
    bridge.onGuestMessage(serializeConfigAllResp({0x11200407, 0x11400100}));

    ASSERT_EQ(received.size(), 4u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    // Duplicate prop 0x11200407=1 was deduplicated; racing prop 0x11400100=99
    // and post-property prop 0x11200407=2 follow the snapshot in order.
    EXPECT_EQ(received[2].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[2].value(0).prop(), 0x11400100);
    EXPECT_EQ(received[2].value(0).int32_values(0), 99);
    EXPECT_EQ(received[3].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[3].value(0).prop(), 0x11200407);
    EXPECT_EQ(received[3].value(0).int32_values(0), 2);

    bridge.unsubscribe(subId);
}

TEST(CarServiceTest, PreservesRevertingAsyncUpdateSequenceBeforeSnapshot) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto subId = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    // Snapshot was captured at V1=10, then property changed V1(10) -> V2(20)
    // -> V1(10) before GET_PROPERTY_ALL_RESP arrived. Both V2(20) and the
    // reverting V1(10) must survive so the subscriber ends at V1(10).
    bridge.onGuestMessage(serializeAsyncUpdate(0x11400100, 20, 0));
    bridge.onGuestMessage(serializeAsyncUpdate(0x11400100, 10, 0));
    bridge.onGuestMessage(serializePropertyAllResp({{0x11400100, 10, 100}}));
    bridge.onGuestMessage(serializeConfigAllResp({0x11400100}));

    ASSERT_EQ(received.size(), 4u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(received[2].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[2].value(0).int32_values(0), 20);
    EXPECT_EQ(received[3].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[3].value(0).int32_values(0), 10);

    bridge.unsubscribe(subId);
}

TEST(CarServiceTest,
     SecondPropertySnapshotBeforeConfigPreservesChronologicalOrder) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto subId = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    // First snapshot arrives while still waiting for GET_CONFIG_ALL_RESP.
    bridge.onGuestMessage(serializePropertyAllResp({{0x11400100, 10, 100}}));
    // Intermediate async update sets prop to 20.
    bridge.onGuestMessage(serializeAsyncUpdate(0x11400100, 20, 200));

    // A client explicitly requests GET_PROPERTY_ALL_CMD, and guest responds
    // with newer state 30 before GET_CONFIG_ALL_RESP completes.
    EmulatorMessage clientPropAllCmd;
    clientPropAllCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
    std::string cmdBytes;
    ASSERT_TRUE(clientPropAllCmd.SerializeToString(&cmdBytes));
    bridge.onClientOutboundMessage(cmdBytes);
    bridge.onGuestMessage(serializePropertyAllResp({{0x11400100, 30, 300}}));

    // Now GET_CONFIG_ALL_RESP arrives: chronological order must be
    // ConfigAll -> PropertyAll(10) -> Async(20) -> PropertyAll(30).
    bridge.onGuestMessage(serializeConfigAllResp({0x11400100}));

    ASSERT_EQ(received.size(), 4u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(received[1].value(0).int32_values(0), 10);
    EXPECT_EQ(received[2].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[2].value(0).int32_values(0), 20);
    EXPECT_EQ(received[3].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(received[3].value(0).int32_values(0), 30);

    bridge.unsubscribe(subId);
}

TEST(CarServiceTest, SendCarEventWithoutSendCarDataReturnsUnimplemented) {
    QCarDataAgent agentWithoutSend = {};
    std::unique_ptr<grpc::Service> service(
            getCarServiceWithAgent(&agentWithoutSend));
    ASSERT_NE(service, nullptr);

    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    std::unique_ptr<grpc::Server> server = builder.BuildAndStart();

    auto stub = CarService::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));
    grpc::ClientContext ctx;
    CarEvent req;
    EmulatorMessage cmd;
    cmd.set_msg_type(MsgType::GET_CONFIG_ALL_CMD);
    ASSERT_TRUE(cmd.SerializeToString(req.mutable_data()));
    google::protobuf::Empty resp;
    grpc::Status status = stub->sendCarEvent(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::UNIMPLEMENTED);

    grpc::ClientContext streamCtx;
    google::protobuf::Empty streamResp;
    auto writer = stub->sendCarEvents(&streamCtx, &streamResp);
    // The server finishes the stream immediately with UNIMPLEMENTED when
    // sendCarData is absent, so Write() may return false if the close arrives
    // first.
    (void)writer->Write(req);
    writer->WritesDone();
    grpc::Status streamStatus = writer->Finish();
    EXPECT_EQ(streamStatus.error_code(), grpc::StatusCode::UNIMPLEMENTED);

    server->Shutdown();
}

TEST(CarServiceTest, PreBootSubscriptionAndGuestReconnectDeliverCleanSnapshot) {
    // Deterministically verify pre-boot subscription, partial snapshot reset on
    // disconnect, and clean snapshot delivery after reconnect without sleeps.
    std::vector<MsgType> sentCmds;
    CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
        sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
    });

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });
    EXPECT_TRUE(sentCmds.empty());
    EXPECT_TRUE(received.empty());

    // Simulate guest VHAL connecting and disconnecting mid-snapshot, then
    // reconnecting cleanly with updated config and property state.
    bridge.onGuestConnectionChanged(true);
    ASSERT_EQ(sentCmds.size(), 2u);
    EXPECT_EQ(sentCmds[0], MsgType::GET_CONFIG_ALL_CMD);
    EXPECT_EQ(sentCmds[1], MsgType::GET_PROPERTY_ALL_CMD);

    bridge.onGuestMessage(serializeConfigAllResp({0x111}));
    EXPECT_TRUE(received.empty());
    bridge.onGuestConnectionChanged(false);
    EXPECT_TRUE(received.empty());

    sentCmds.clear();
    bridge.onGuestConnectionChanged(true);
    ASSERT_EQ(sentCmds.size(), 2u);
    bridge.onGuestMessage(serializeConfigAllResp({0x222}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x222, 7, 500}}));

    ASSERT_EQ(received.size(), 2u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    ASSERT_EQ(received[0].config_size(), 1);
    EXPECT_EQ(received[0].config(0).prop(), 0x222);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    ASSERT_EQ(received[1].value_size(), 1);
    EXPECT_EQ(received[1].value(0).prop(), 0x222);
    EXPECT_EQ(received[1].value(0).int32_values(0), 7);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     StaleConnectionGenerationSuppressesDuplicateSnapshotCommands) {
    std::vector<MsgType> wireSentCmds;
    CarVhalEventBridge* bridgePtr = nullptr;
    bool injectReconnectOnce = false;

    CarVhalEventBridge bridge(
            [&](std::string_view raw, const std::function<bool()>& shouldSend) {
                if (injectReconnectOnce) {
                    injectReconnectOnce = false;
                    // Simulate guest disconnect + reconnect on the VmLock
                    // thread in the gap after subscribe() released mMutex and
                    // before sendToGuest acquired VmLock.
                    bridgePtr->onGuestConnectionChanged(false);
                    bridgePtr->onGuestConnectionChanged(true);
                }
                if (!shouldSend || shouldSend()) {
                    wireSentCmds.push_back(
                            parseEmulatorMessage(raw).msg_type());
                }
            });
    bridgePtr = &bridge;
    bridge.onGuestConnectionChanged(true);

    // Initialize a live subscriber first.
    std::vector<EmulatorMessage> liveEvents;
    auto liveSub = bridge.subscribe([&liveEvents](std::string_view raw) {
        liveEvents.push_back(parseEmulatorMessage(raw));
    });
    ASSERT_EQ(wireSentCmds.size(), 2u);
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 1, 100}}));
    ASSERT_EQ(liveEvents.size(), 2u);
    wireSentCmds.clear();

    // Now subscribe a second client while injecting a disconnect + reconnect
    // before the preempted subscribe() send executes. Only the new generation's
    // single snapshot pair should hit the wire.
    injectReconnectOnce = true;
    std::vector<EmulatorMessage> lateEvents;
    auto lateSub = bridge.subscribe([&lateEvents](std::string_view raw) {
        lateEvents.push_back(parseEmulatorMessage(raw));
    });
    ASSERT_EQ(wireSentCmds.size(), 2u);
    EXPECT_EQ(wireSentCmds[0], MsgType::GET_CONFIG_ALL_CMD);
    EXPECT_EQ(wireSentCmds[1], MsgType::GET_PROPERTY_ALL_CMD);

    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 2, 200}}));
    EXPECT_EQ(lateEvents.size(), 2u);
    // Live subscriber must NOT receive unsolicited snapshots.
    EXPECT_EQ(liveEvents.size(), 2u);

    bridge.unsubscribe(lateSub);
    bridge.unsubscribe(liveSub);
}

TEST(CarServiceTest,
     FifoRequestOriginMatchesWireOrderBetweenInternalAndClientSnapshots) {
    std::vector<MsgType> wireSentCmds;
    CarVhalEventBridge bridge(
            [&wireSentCmds](std::string_view raw,
                            const std::function<bool()>& shouldSend) {
                if (!shouldSend || shouldSend()) {
                    wireSentCmds.push_back(
                            parseEmulatorMessage(raw).msg_type());
                }
            });
    bridge.onGuestConnectionChanged(true);

    // Initialize liveSub first.
    std::vector<EmulatorMessage> liveEvents;
    auto liveSub = bridge.subscribe([&liveEvents](std::string_view raw) {
        liveEvents.push_back(parseEmulatorMessage(raw));
    });
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 1, 100}}));
    ASSERT_EQ(liveEvents.size(), 2u);
    wireSentCmds.clear();

    // Case: Internal subscribe() wins VmLock and hits the wire FIRST, followed
    // by an explicit client GET_PROPERTY_ALL_CMD hitting the wire SECOND.
    // The first GET_PROPERTY_ALL_RESP (value=10, internal) must NOT be
    // broadcast to liveSub, whereas the second GET_PROPERTY_ALL_RESP (value=99,
    // client) MUST be delivered to both liveSub and lateSub.
    std::vector<EmulatorMessage> lateEvents;
    auto lateSub = bridge.subscribe([&lateEvents](std::string_view raw) {
        lateEvents.push_back(parseEmulatorMessage(raw));
    });
    ASSERT_EQ(wireSentCmds.size(), 2u);

    EmulatorMessage clientPropCmd;
    clientPropCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
    std::string clientCmdBytes;
    ASSERT_TRUE(clientPropCmd.SerializeToString(&clientCmdBytes));
    bridge.onClientOutboundMessage(clientCmdBytes);

    // Response 1: internal snapshot response (kInternal at front of FIFO).
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 10, 200}}));
    EXPECT_EQ(liveEvents.size(), 2u);
    ASSERT_EQ(lateEvents.size(), 2u);
    EXPECT_EQ(lateEvents[1].value(0).int32_values(0), 10);

    // Response 2: explicit client snapshot response (kClient second in FIFO).
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 99, 300}}));
    ASSERT_EQ(liveEvents.size(), 3u);
    EXPECT_EQ(liveEvents[2].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(liveEvents[2].value(0).int32_values(0), 99);
    ASSERT_EQ(lateEvents.size(), 3u);
    EXPECT_EQ(lateEvents[2].value(0).int32_values(0), 99);

    bridge.unsubscribe(lateSub);
    bridge.unsubscribe(liveSub);
}

TEST(CarServiceTest, BoundsPreInitBuffersWhenSnapshotResponseIsDelayed) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    const size_t totalSent = CarVhalEventBridge::kMaxBufferedPreInitMessages + 50;
    for (size_t i = 0; i < totalSent; ++i) {
        bridge.onGuestMessage(
                serializeAsyncUpdate(0x11400100, static_cast<int32_t>(i + 1),
                                     static_cast<int64_t>(i + 10)));
    }

    bridge.onGuestMessage(serializeConfigAllResp({0x11400100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x11400100, 0, 1}}));

    // Config + Property snapshot + at most kMaxBufferedPreInitMessages updates,
    // retaining the newest updates including the final value `totalSent`.
    ASSERT_EQ(received.size(),
              2u + CarVhalEventBridge::kMaxBufferedPreInitMessages);
    EXPECT_EQ(received.back().msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received.back().value(0).int32_values(0),
              static_cast<int32_t>(totalSent));

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     FallbackAgentWithoutConnectionCallbackAndSendCarEventsStream) {
    FakeCarDataBackend backend;
    backend.setSnapshotData({0x301}, {{0x301, 10, 100}});
    backend.setAutoRespond(true);
    backend.setGuestConnected(true);

    // Construct an agent without connection or outbound send-observer hooks to
    // exercise both the immediate-connected fallback in CarImpl::CarImpl and
    // the !mHasSendObserver branch in CarImpl::dispatchClientEvent.
    QCarDataAgent fallbackAgent = *backend.agent();
    fallbackAgent.registerCarConnectionCallback = nullptr;
    fallbackAgent.unregisterCarConnectionCallback = nullptr;
    fallbackAgent.registerCarSendCallback = nullptr;
    fallbackAgent.unregisterCarSendCallback = nullptr;

    std::unique_ptr<grpc::Service> service(
            getCarServiceWithAgent(&fallbackAgent));
    ASSERT_NE(service, nullptr);

    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    std::unique_ptr<grpc::Server> server = builder.BuildAndStart();

    auto stub = CarService::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));
    grpc::ClientContext recvCtx;
    recvCtx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(5));
    google::protobuf::Empty empty;
    auto reader = stub->receiveCarEvents(&recvCtx, empty);

    CarEvent initCfg;
    CarEvent initProp;
    ASSERT_TRUE(reader->Read(&initCfg));
    ASSERT_TRUE(reader->Read(&initProp));
    EXPECT_EQ(parseEmulatorMessage(initCfg.data()).msg_type(),
              MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(parseEmulatorMessage(initProp.data()).msg_type(),
              MsgType::GET_PROPERTY_ALL_RESP);

    // Disable auto-respond to verify FIFO origin tracking through the
    // !mHasSendObserver branch: send an explicit client GET_PROPERTY_ALL_CMD
    // via sendCarEvents before opening a second subscriber (which queues an
    // internal snapshot). The first GET_PROPERTY_ALL_RESP must still reach the
    // live subscriber as kClient, while the second (kInternal) must only
    // initialize reader2.
    backend.setAutoRespond(false);
    grpc::ClientContext sendCtx;
    google::protobuf::Empty sendResp;
    auto writer = stub->sendCarEvents(&sendCtx, &sendResp);
    EmulatorMessage propCmd;
    propCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
    CarEvent outEvent;
    ASSERT_TRUE(propCmd.SerializeToString(outEvent.mutable_data()));
    ASSERT_TRUE(writer->Write(outEvent));
    writer->WritesDone();
    EXPECT_TRUE(writer->Finish().ok());
    ASSERT_TRUE(backend.waitForSentCommandCount(3));

    grpc::ClientContext recvCtx2;
    recvCtx2.set_deadline(std::chrono::system_clock::now() +
                          std::chrono::seconds(5));
    auto reader2 = stub->receiveCarEvents(&recvCtx2, empty);
    ASSERT_TRUE(backend.waitForSentCommandCount(5));

    // Response 1: explicit client GET_PROPERTY_ALL_CMD -> must reach reader1.
    backend.sendFromGuest(serializePropertyAllResp({{0x301, 99, 200}}));
    // Response 2: reader2's internal snapshot pair -> must not spam reader1.
    backend.sendFromGuest(serializeConfigAllResp({0x301}));
    backend.sendFromGuest(serializePropertyAllResp({{0x301, 100, 300}}));
    // Marker async update to confirm reader1 skipped the internal snapshot.
    backend.sendFromGuest(serializeAsyncUpdate(0x301, 101, 400));

    CarEvent refreshedProp;
    ASSERT_TRUE(reader->Read(&refreshedProp));
    EmulatorMessage refreshedMsg = parseEmulatorMessage(refreshedProp.data());
    EXPECT_EQ(refreshedMsg.msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    ASSERT_EQ(refreshedMsg.value_size(), 1);
    EXPECT_EQ(refreshedMsg.value(0).int32_values(0), 99);

    CarEvent liveAsync;
    ASSERT_TRUE(reader->Read(&liveAsync));
    EmulatorMessage liveAsyncMsg = parseEmulatorMessage(liveAsync.data());
    EXPECT_EQ(liveAsyncMsg.msg_type(), MsgType::SET_PROPERTY_ASYNC);
    ASSERT_EQ(liveAsyncMsg.value_size(), 1);
    EXPECT_EQ(liveAsyncMsg.value(0).int32_values(0), 101);

    CarEvent sub2Cfg;
    CarEvent sub2Prop;
    ASSERT_TRUE(reader2->Read(&sub2Cfg));
    ASSERT_TRUE(reader2->Read(&sub2Prop));
    EXPECT_EQ(parseEmulatorMessage(sub2Cfg.data()).msg_type(),
              MsgType::GET_CONFIG_ALL_RESP);
    EmulatorMessage sub2PropMsg = parseEmulatorMessage(sub2Prop.data());
    EXPECT_EQ(sub2PropMsg.msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    ASSERT_EQ(sub2PropMsg.value_size(), 1);
    EXPECT_EQ(sub2PropMsg.value(0).int32_values(0), 100);

    recvCtx2.TryCancel();
    recvCtx.TryCancel();
    server->Shutdown();
}

TEST(CarServiceTest,
     SecondSubscriberDoesNotSpamLiveSubscriberWhileClientRequestsStillWork) {
    std::vector<MsgType> sentCmds;
    CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
        sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
    });
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> sub1Events;
    auto sub1 = bridge.subscribe([&sub1Events](std::string_view raw) {
        sub1Events.push_back(parseEmulatorMessage(raw));
    });
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 1, 100}}));
    ASSERT_EQ(sub1Events.size(), 2u);

    // Subscribing a second client triggers an internal snapshot for sub2
    // without re-sending GET_CONFIG_ALL_RESP / GET_PROPERTY_ALL_RESP to sub1.
    std::vector<EmulatorMessage> sub2Events;
    auto sub2 = bridge.subscribe([&sub2Events](std::string_view raw) {
        sub2Events.push_back(parseEmulatorMessage(raw));
    });
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 1, 100}}));
    ASSERT_EQ(sub2Events.size(), 2u);
    EXPECT_EQ(sub1Events.size(), 2u);

    // Explicit client GET_CONFIG_ALL_CMD via sendCarEvent still delivers to
    // live subscribers.
    EmulatorMessage clientCmd;
    clientCmd.set_msg_type(MsgType::GET_CONFIG_ALL_CMD);
    std::string serializedCmd;
    ASSERT_TRUE(clientCmd.SerializeToString(&serializedCmd));
    bridge.onClientOutboundMessage(serializedCmd);
    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    EXPECT_EQ(sub1Events.size(), 3u);
    EXPECT_EQ(sub2Events.size(), 3u);

    bridge.unsubscribe(sub1);
    bridge.unsubscribe(sub2);
}

TEST(CarServiceTest, ReentrantUnsubscribeInsideCallbackDoesNotDeadlockOrDeliverMore) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    CarVhalEventBridge::SubscriptionId subId = 0;
    int callCount = 0;
    subId = bridge.subscribe([&bridge, &subId, &callCount](std::string_view) {
        ++callCount;
        // Unsubscribe on the very first delivered message (GET_CONFIG_ALL_RESP).
        bridge.unsubscribe(subId);
    });

    bridge.onGuestMessage(serializeConfigAllResp({0x100}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x100, 1, 100}}));
    bridge.onGuestMessage(serializeAsyncUpdate(0x100, 2, 200));

    // Only GET_CONFIG_ALL_RESP should have been delivered before unsubscribe()
    // deactivated the slot and cleared the remaining queued messages.
    EXPECT_EQ(callCount, 1);
}

TEST(CarServiceTest,
     PreservesStatusOnlyAsyncUpdatesWithEqualOrMissingTimestamps) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    constexpr int32_t kPropEqualTs = 0x201;
    constexpr int32_t kPropMissingTs = 0x202;
    constexpr int32_t kPropRedundant = 0x203;
    constexpr int64_t kSnapshotTimestamp = 100;
    constexpr int32_t kSampleValue = 7;

    // 1. Equal timestamp, status changed AVAILABLE -> UNAVAILABLE: must keep.
    EmulatorMessage asyncEqualTs;
    asyncEqualTs.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
    auto* valEqualTs = asyncEqualTs.add_value();
    valEqualTs->set_prop(kPropEqualTs);
    valEqualTs->add_int32_values(kSampleValue);
    valEqualTs->set_timestamp(kSnapshotTimestamp);
    valEqualTs->set_status(emulator::VehiclePropStatus::UNAVAILABLE);
    std::string rawEqualTs;
    ASSERT_TRUE(asyncEqualTs.SerializeToString(&rawEqualTs));
    bridge.onGuestMessage(rawEqualTs);

    // 2. Missing timestamp, status changed AVAILABLE -> ERROR: must keep.
    EmulatorMessage asyncMissingTs;
    asyncMissingTs.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
    auto* valMissingTs = asyncMissingTs.add_value();
    valMissingTs->set_prop(kPropMissingTs);
    valMissingTs->add_int32_values(kSampleValue);
    valMissingTs->set_status(emulator::VehiclePropStatus::ERROR);
    std::string rawMissingTs;
    ASSERT_TRUE(asyncMissingTs.SerializeToString(&rawMissingTs));
    bridge.onGuestMessage(rawMissingTs);

    // 3. Equal timestamp and identical UNAVAILABLE status + value: must drop.
    EmulatorMessage asyncRedundant;
    asyncRedundant.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
    auto* valRedundant = asyncRedundant.add_value();
    valRedundant->set_prop(kPropRedundant);
    valRedundant->add_int32_values(kSampleValue);
    valRedundant->set_timestamp(kSnapshotTimestamp);
    valRedundant->set_status(emulator::VehiclePropStatus::UNAVAILABLE);
    std::string rawRedundant;
    ASSERT_TRUE(asyncRedundant.SerializeToString(&rawRedundant));
    bridge.onGuestMessage(rawRedundant);

    bridge.onGuestMessage(
            serializeConfigAllResp({kPropEqualTs, kPropMissingTs, kPropRedundant}));

    EmulatorMessage propSnap;
    propSnap.set_msg_type(MsgType::GET_PROPERTY_ALL_RESP);
    propSnap.set_status(emulator::RESULT_OK);

    auto* snap1 = propSnap.add_value();
    snap1->set_prop(kPropEqualTs);
    snap1->add_int32_values(kSampleValue);
    snap1->set_timestamp(kSnapshotTimestamp);
    snap1->set_status(emulator::VehiclePropStatus::AVAILABLE);

    auto* snap2 = propSnap.add_value();
    snap2->set_prop(kPropMissingTs);
    snap2->add_int32_values(kSampleValue);
    snap2->set_timestamp(kSnapshotTimestamp);
    snap2->set_status(emulator::VehiclePropStatus::AVAILABLE);

    auto* snap3 = propSnap.add_value();
    snap3->set_prop(kPropRedundant);
    snap3->add_int32_values(kSampleValue);
    snap3->set_timestamp(kSnapshotTimestamp);
    snap3->set_status(emulator::VehiclePropStatus::UNAVAILABLE);

    std::string rawSnap;
    ASSERT_TRUE(propSnap.SerializeToString(&rawSnap));
    bridge.onGuestMessage(rawSnap);

    // Expected: GET_CONFIG_ALL_RESP, GET_PROPERTY_ALL_RESP, asyncEqualTs,
    // asyncMissingTs (asyncRedundant deduplicated).
    ASSERT_EQ(received.size(), 4u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    ASSERT_EQ(received[2].value_size(), 1);
    EXPECT_EQ(received[2].value(0).prop(), kPropEqualTs);
    EXPECT_EQ(received[2].value(0).status(),
              emulator::VehiclePropStatus::UNAVAILABLE);
    ASSERT_EQ(received[3].value_size(), 1);
    EXPECT_EQ(received[3].value(0).prop(), kPropMissingTs);
    EXPECT_EQ(received[3].value(0).status(),
              emulator::VehiclePropStatus::ERROR);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     NewSubscriberDoesNotAdoptStalePreSubscriptionPropertySnapshot) {
    constexpr int32_t kPropId = 0x100;
    constexpr int32_t kInitialValue = 1;
    constexpr int32_t kStaleSnapshotValue = 10;
    constexpr int32_t kFreshValue = 20;
    constexpr int64_t kInitialTs = 50;
    constexpr int64_t kStaleTs = 100;
    constexpr int64_t kFreshTs = 200;

    // Case 1: Coalescing onto an earlier subscriber's in-flight internal
    // GET_PROPERTY_ALL_CMD after a racing SET_PROPERTY_ASYNC arrived.
    {
        std::vector<MsgType> sentCmds;
        CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
            sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
        });
        bridge.onGuestConnectionChanged(true);

        std::vector<EmulatorMessage> sub1Events;
        auto sub1 = bridge.subscribe([&sub1Events](std::string_view raw) {
            sub1Events.push_back(parseEmulatorMessage(raw));
        });
        // Guest captured prop=10 (ts=100), then binder emitted async=20 first.
        bridge.onGuestMessage(
                serializeAsyncUpdate(kPropId, kFreshValue, kFreshTs));

        // sub2 subscribes after async=20 arrived and therefore never buffered
        // it; it must request a fresh property snapshot rather than coalescing.
        std::vector<EmulatorMessage> sub2Events;
        auto sub2 = bridge.subscribe([&sub2Events](std::string_view raw) {
            sub2Events.push_back(parseEmulatorMessage(raw));
        });
        ASSERT_EQ(sentCmds.size(), 3u);
        EXPECT_EQ(sentCmds[2], MsgType::GET_PROPERTY_ALL_CMD);

        bridge.onGuestMessage(serializeConfigAllResp({kPropId}));
        bridge.onGuestMessage(serializePropertyAllResp(
                {{kPropId, kStaleSnapshotValue, kStaleTs}}));
        ASSERT_EQ(sub1Events.size(), 3u);
        EXPECT_EQ(sub1Events[2].value(0).int32_values(0), kFreshValue);
        EXPECT_TRUE(sub2Events.empty());

        bridge.onGuestMessage(
                serializePropertyAllResp({{kPropId, kFreshValue, kFreshTs}}));
        EXPECT_EQ(sub1Events.size(), 3u);
        ASSERT_EQ(sub2Events.size(), 2u);
        EXPECT_EQ(sub2Events[1].value(0).int32_values(0), kFreshValue);

        bridge.unsubscribe(sub1);
        bridge.unsubscribe(sub2);
    }

    // Case 2: Explicit client GET_PROPERTY_ALL_CMD in flight when newSub joins.
    {
        std::vector<MsgType> sentCmds;
        CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
            sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
        });
        bridge.onGuestConnectionChanged(true);

        std::vector<EmulatorMessage> liveEvents;
        auto liveSub = bridge.subscribe([&liveEvents](std::string_view raw) {
            liveEvents.push_back(parseEmulatorMessage(raw));
        });
        bridge.onGuestMessage(serializeConfigAllResp({kPropId}));
        bridge.onGuestMessage(
                serializePropertyAllResp({{kPropId, kInitialValue, kInitialTs}}));
        sentCmds.clear();

        EmulatorMessage clientCmd;
        clientCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
        std::string clientCmdBytes;
        ASSERT_TRUE(clientCmd.SerializeToString(&clientCmdBytes));
        bridge.onClientOutboundMessage(clientCmdBytes);
        bridge.onGuestMessage(
                serializeAsyncUpdate(kPropId, kFreshValue, kFreshTs));

        std::vector<EmulatorMessage> newEvents;
        auto newSub = bridge.subscribe([&newEvents](std::string_view raw) {
            newEvents.push_back(parseEmulatorMessage(raw));
        });
        ASSERT_EQ(sentCmds.size(), 2u);

        // Pre-subscription client response (10) must not initialize newSub.
        bridge.onGuestMessage(serializePropertyAllResp(
                {{kPropId, kStaleSnapshotValue, kStaleTs}}));
        EXPECT_TRUE(newEvents.empty());

        bridge.onGuestMessage(serializeConfigAllResp({kPropId}));
        bridge.onGuestMessage(
                serializePropertyAllResp({{kPropId, kFreshValue, kFreshTs}}));
        ASSERT_EQ(newEvents.size(), 2u);
        EXPECT_EQ(newEvents[1].value(0).int32_values(0), kFreshValue);

        bridge.unsubscribe(liveSub);
        bridge.unsubscribe(newSub);
    }
}

TEST(CarServiceTest,
     InferredConnectionInOnGuestMessageRequestsInitialSnapshots) {
    std::vector<MsgType> sentCmds;
    CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
        sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
    });

    // Subscribe while mGuestConnected is still false (transport without
    // connection callbacks).
    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });
    EXPECT_TRUE(sentCmds.empty());

    constexpr int32_t kPropId = 0x301;
    constexpr int32_t kSnapValue = 10;
    constexpr int32_t kAsyncValue = 42;
    constexpr int64_t kSnapTs = 100;
    constexpr int64_t kAsyncTs = 200;

    // First inbound guest message flips mGuestConnected false -> true and must
    // trigger both initial snapshot requests while buffering the async update.
    bridge.onGuestMessage(serializeAsyncUpdate(kPropId, kAsyncValue, kAsyncTs));
    ASSERT_EQ(sentCmds.size(), 2u);
    EXPECT_EQ(sentCmds[0], MsgType::GET_CONFIG_ALL_CMD);
    EXPECT_EQ(sentCmds[1], MsgType::GET_PROPERTY_ALL_CMD);
    EXPECT_TRUE(received.empty());

    bridge.onGuestMessage(serializeConfigAllResp({kPropId}));
    bridge.onGuestMessage(
            serializePropertyAllResp({{kPropId, kSnapValue, kSnapTs}}));

    ASSERT_EQ(received.size(), 3u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(received[1].value(0).int32_values(0), kSnapValue);
    EXPECT_EQ(received[2].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(received[2].value(0).int32_values(0), kAsyncValue);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     ExternalNonGrpcSendCarDataIsTrackedWithoutCorruptingBridgeOrigins) {
    FakeCarDataBackend backend;
    backend.setAutoRespond(false);
    backend.setGuestConnected(true);

    std::unique_ptr<grpc::Service> service(
            getCarServiceWithAgent(backend.agent()));
    ASSERT_NE(service, nullptr);

    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    std::unique_ptr<grpc::Server> server(builder.BuildAndStart());
    ASSERT_NE(server, nullptr);

    auto channel = server->InProcessChannel(grpc::ChannelArguments());
    auto stub = CarService::NewStub(channel);

    constexpr int32_t kPropId = 0x401;

    // 1. Establish and initialize a live gRPC subscriber.
    grpc::ClientContext liveCtx;
    google::protobuf::Empty emptyReq;
    auto liveStream = stub->receiveCarEvents(&liveCtx, emptyReq);
    ASSERT_TRUE(backend.waitForSentCommandCount(2));
    backend.sendFromGuest(serializeConfigAllResp({kPropId}));
    backend.sendFromGuest(serializePropertyAllResp({{kPropId, 1, 50}}));

    CarEvent ev;
    ASSERT_TRUE(liveStream->Read(&ev));
    EXPECT_EQ(parseEmulatorMessage(ev.data()).msg_type(),
              MsgType::GET_CONFIG_ALL_RESP);
    ASSERT_TRUE(liveStream->Read(&ev));
    EXPECT_EQ(parseEmulatorMessage(ev.data()).msg_type(),
              MsgType::GET_PROPERTY_ALL_RESP);

    // 2. A non-gRPC host caller (e.g. CarDataPage / VhalTable) sends
    // GET_PROPERTY_ALL_CMD directly via QCarDataAgent::sendCarData.
    EmulatorMessage uiCmd;
    uiCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
    uiCmd.set_status(Status::RESULT_OK);
    std::string uiCmdBytes;
    ASSERT_TRUE(uiCmd.SerializeToString(&uiCmdBytes));
    backend.agent()->sendCarData(uiCmdBytes.data(),
                                 static_cast<int>(uiCmdBytes.size()));
    ASSERT_TRUE(backend.waitForSentCommandCount(3));

    // A racing async update arrives before the second gRPC client subscribes.
    backend.sendFromGuest(serializeAsyncUpdate(kPropId, 20, 200));
    ASSERT_TRUE(liveStream->Read(&ev));
    EXPECT_EQ(parseEmulatorMessage(ev.data()).msg_type(),
              MsgType::SET_PROPERTY_ASYNC);

    // 3. A second gRPC subscriber connects; the bridge issues internal
    // GET_CONFIG_ALL_CMD + GET_PROPERTY_ALL_CMD.
    grpc::ClientContext newCtx;
    auto newStream = stub->receiveCarEvents(&newCtx, emptyReq);
    ASSERT_TRUE(backend.waitForSentCommandCount(5));

    // 4. Guest first replies to the non-gRPC caller's pre-subscription
    // GET_PROPERTY_ALL_CMD (stale value 10): must be attributed as kClient
    // (delivered to liveStream, ignored for newStream initialization).
    backend.sendFromGuest(serializePropertyAllResp({{kPropId, 10, 100}}));
    ASSERT_TRUE(liveStream->Read(&ev));
    {
        EmulatorMessage liveMsg = parseEmulatorMessage(ev.data());
        EXPECT_EQ(liveMsg.msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
        ASSERT_EQ(liveMsg.value_size(), 1);
        EXPECT_EQ(liveMsg.value(0).int32_values(0), 10);
    }

    // 5. Guest then replies to the bridge's internal GET_CONFIG_ALL_CMD and
    // GET_PROPERTY_ALL_CMD (fresh value 20): initializes newStream without
    // spamming liveStream.
    backend.sendFromGuest(serializeConfigAllResp({kPropId}));
    backend.sendFromGuest(serializePropertyAllResp({{kPropId, 20, 200}}));

    ASSERT_TRUE(newStream->Read(&ev));
    EXPECT_EQ(parseEmulatorMessage(ev.data()).msg_type(),
              MsgType::GET_CONFIG_ALL_RESP);
    ASSERT_TRUE(newStream->Read(&ev));
    {
        EmulatorMessage newMsg = parseEmulatorMessage(ev.data());
        EXPECT_EQ(newMsg.msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
        ASSERT_EQ(newMsg.value_size(), 1);
        EXPECT_EQ(newMsg.value(0).int32_values(0), 20);
    }

    // Verify liveStream was NOT spammed with internal snapshot responses by
    // sending a sentinel async update and checking it is the very next event.
    backend.sendFromGuest(serializeAsyncUpdate(kPropId, 99, 300));
    ASSERT_TRUE(liveStream->Read(&ev));
    {
        EmulatorMessage liveMsg = parseEmulatorMessage(ev.data());
        EXPECT_EQ(liveMsg.msg_type(), MsgType::SET_PROPERTY_ASYNC);
        ASSERT_EQ(liveMsg.value_size(), 1);
        EXPECT_EQ(liveMsg.value(0).int32_values(0), 99);
    }

    liveCtx.TryCancel();
    newCtx.TryCancel();
    server->Shutdown();
}

TEST(CarServiceTest,
     PreservesArrivalOrderBetweenPassthroughAndPreSnapshotAsyncEvents) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    constexpr int32_t kPropId = 0x11400100;
    EmulatorMessage getPropResp;
    getPropResp.set_msg_type(MsgType::GET_PROPERTY_RESP);
    getPropResp.set_status(Status::RESULT_OK);
    auto* val = getPropResp.add_value();
    val->set_prop(kPropId);
    val->set_area_id(0);
    val->add_int32_values(10);
    val->set_timestamp(100);
    std::string rawGetPropResp;
    ASSERT_TRUE(getPropResp.SerializeToString(&rawGetPropResp));

    // Arrival order before snapshots complete: GET_PROPERTY_RESP(10),
    // SET_PROPERTY_ASYNC(20), GET_PROPERTY_ALL_RESP(10), GET_CONFIG_ALL_RESP.
    bridge.onGuestMessage(rawGetPropResp);
    bridge.onGuestMessage(serializeAsyncUpdate(kPropId, 20, 200));
    bridge.onGuestMessage(serializePropertyAllResp({{kPropId, 10, 100}}));
    bridge.onGuestMessage(serializeConfigAllResp({kPropId}));

    ASSERT_EQ(received.size(), 4u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(received[2].msg_type(), MsgType::GET_PROPERTY_RESP);
    ASSERT_EQ(received[2].value_size(), 1);
    EXPECT_EQ(received[2].value(0).int32_values(0), 10);
    EXPECT_EQ(received[3].msg_type(), MsgType::SET_PROPERTY_ASYNC);
    ASSERT_EQ(received[3].value_size(), 1);
    EXPECT_EQ(received[3].value(0).int32_values(0), 20);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     PreReadyTransportAcceptedOutboundCommandPreservesFifoOriginOrdering) {
    std::vector<MsgType> sentCmds;
    CarVhalEventBridge bridge([&sentCmds](std::string_view raw) {
        sentCmds.push_back(parseEmulatorMessage(raw).msg_type());
    });

    // Session 1: initialize liveSub so we can verify it is not spammed by
    // internal snapshot commands after reconnect.
    bridge.onGuestConnectionChanged(true);
    std::vector<EmulatorMessage> liveReceived;
    auto liveSub = bridge.subscribe([&liveReceived](std::string_view raw) {
        liveReceived.push_back(parseEmulatorMessage(raw));
    });
    bridge.onGuestMessage(serializeConfigAllResp({0x101}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x101, 1, 10}}));
    ASSERT_EQ(liveReceived.size(), 2u);
    liveReceived.clear();
    sentCmds.clear();

    // Disconnect, then subscribe a new uninitialized subscriber.
    bridge.onGuestConnectionChanged(false);
    std::vector<EmulatorMessage> newReceived;
    auto newSub = bridge.subscribe([&newReceived](std::string_view raw) {
        newReceived.push_back(parseEmulatorMessage(raw));
    });
    EXPECT_TRUE(sentCmds.empty());

    // Simulate a transport-accepted outbound client GET_CONFIG_ALL_CMD +
    // GET_PROPERTY_ALL_CMD observed during the connect transition right before
    // this bridge receives onGuestConnectionChanged(true) (e.g. from another
    // connection listener invoked earlier in the same callback loop).
    EmulatorMessage clientCfgCmd;
    clientCfgCmd.set_msg_type(MsgType::GET_CONFIG_ALL_CMD);
    std::string clientCfgBytes;
    ASSERT_TRUE(clientCfgCmd.SerializeToString(&clientCfgBytes));
    EmulatorMessage clientPropCmd;
    clientPropCmd.set_msg_type(MsgType::GET_PROPERTY_ALL_CMD);
    std::string clientPropBytes;
    ASSERT_TRUE(clientPropCmd.SerializeToString(&clientPropBytes));

    bridge.onClientOutboundMessage(clientCfgBytes, /*transportAccepted=*/true);
    bridge.onClientOutboundMessage(clientPropBytes, /*transportAccepted=*/true);

    // Bridge now receives ready(true) and sends its internal snapshot commands
    // behind the client commands on the wire: [kClient, kInternal].
    bridge.onGuestConnectionChanged(true);
    ASSERT_EQ(sentCmds.size(), 2u);
    EXPECT_EQ(sentCmds[0], MsgType::GET_CONFIG_ALL_CMD);
    EXPECT_EQ(sentCmds[1], MsgType::GET_PROPERTY_ALL_CMD);

    // Guest responds in FIFO order:
    // 1) Responses to the pre-ready client commands -> delivered to liveSub;
    //    clientPropResp must NOT satisfy newSub's minPropertySeq.
    bridge.onGuestMessage(serializeConfigAllResp({0x101}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x101, 5, 50}}));
    ASSERT_EQ(liveReceived.size(), 2u);
    EXPECT_EQ(liveReceived[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(liveReceived[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(liveReceived[1].value(0).int32_values(0), 5);
    EXPECT_TRUE(newReceived.empty());

    // 2) Responses to the bridge's internal commands -> initialize newSub with
    //    fresh value 6 and must NOT spam liveSub.
    bridge.onGuestMessage(serializeConfigAllResp({0x101}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x101, 6, 60}}));
    EXPECT_EQ(liveReceived.size(), 2u);
    ASSERT_EQ(newReceived.size(), 2u);
    EXPECT_EQ(newReceived[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(newReceived[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    EXPECT_EQ(newReceived[1].value(0).int32_values(0), 6);

    bridge.unsubscribe(liveSub);
    bridge.unsubscribe(newSub);
}

TEST(CarServiceTest, RejectsEmptyAndOversizedOutboundCarEvents) {
    FakeCarDataBackend backend;
    backend.setGuestConnected(true);

    std::unique_ptr<grpc::Service> service(
            getCarServiceWithAgent(backend.agent()));
    ASSERT_NE(service, nullptr);

    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);

    auto stub = CarService::NewStub(
            server->InProcessChannel(grpc::ChannelArguments()));
    google::protobuf::Empty resp;

    // 1. Unary sendCarEvent rejects empty payload.
    {
        grpc::ClientContext ctx;
        CarEvent emptyReq;
        grpc::Status status = stub->sendCarEvent(&ctx, emptyReq, &resp);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // 2. Unary sendCarEvent rejects payload exceeding 4-hex-digit QEMUD limit.
    {
        grpc::ClientContext ctx;
        CarEvent oversizedReq;
        oversizedReq.mutable_data()->assign(0xFFFFu + 1u, 'a');
        grpc::Status status = stub->sendCarEvent(&ctx, oversizedReq, &resp);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // 3. Streaming sendCarEvents rejects empty payload cleanly.
    {
        grpc::ClientContext ctx;
        auto writer = stub->sendCarEvents(&ctx, &resp);
        CarEvent emptyReq;
        (void)writer->Write(emptyReq);
        writer->WritesDone();
        grpc::Status status = writer->Finish();
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // 4. Streaming sendCarEvents rejects oversized payload cleanly.
    {
        grpc::ClientContext ctx;
        auto writer = stub->sendCarEvents(&ctx, &resp);
        CarEvent oversizedReq;
        oversizedReq.mutable_data()->assign(0xFFFFu + 1u, 'b');
        (void)writer->Write(oversizedReq);
        writer->WritesDone();
        grpc::Status status = writer->Finish();
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    EXPECT_TRUE(backend.sentCommands().empty());

    // 5. Boundary payload of exactly 0xFFFF bytes is accepted.
    {
        EmulatorMessage maxCmd;
        maxCmd.set_msg_type(MsgType::SET_PROPERTY_CMD);
        auto* val = maxCmd.add_value();
        val->set_prop(0x11400100);
        std::string serialized;
        ASSERT_TRUE(maxCmd.SerializeToString(&serialized));
        // Pad bytes_value so serialized payload is exact 0xFFFF bytes.
        val->set_bytes_value(std::string(0xFFFFu - 32u, 'x'));
        ASSERT_TRUE(maxCmd.SerializeToString(&serialized));
        ASSERT_LE(serialized.size(), 0xFFFFu);
        if (serialized.size() < 0xFFFFu) {
            val->mutable_bytes_value()->append(0xFFFFu - serialized.size(),
                                               'x');
            ASSERT_TRUE(maxCmd.SerializeToString(&serialized));
        }
        ASSERT_EQ(serialized.size(), 0xFFFFu);

        grpc::ClientContext ctx;
        CarEvent maxReq;
        maxReq.set_data(serialized);
        grpc::Status status = stub->sendCarEvent(&ctx, maxReq, &resp);
        EXPECT_TRUE(status.ok());
        ASSERT_TRUE(backend.waitForSentCommandCount(1));
        EXPECT_EQ(backend.sentCommands()[0], MsgType::SET_PROPERTY_CMD);
    }

    server->Shutdown();
}

TEST(CarServiceTest, DropsOversizedGuestSnapshotsWithoutRetainingMemory) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    // Oversized GET_CONFIG_ALL_RESP (> kMaxSnapshotBytes) must be dropped.
    EmulatorMessage hugeCfg;
    hugeCfg.set_msg_type(MsgType::GET_CONFIG_ALL_RESP);
    hugeCfg.set_status(Status::RESULT_OK);
    hugeCfg.set_debug_result(
            std::string(CarVhalEventBridge::kMaxSnapshotBytes + 1, 'z'));
    std::string rawHugeCfg;
    ASSERT_TRUE(hugeCfg.SerializeToString(&rawHugeCfg));
    ASSERT_GT(rawHugeCfg.size(), CarVhalEventBridge::kMaxSnapshotBytes);

    bridge.onGuestMessage(rawHugeCfg);
    bridge.onGuestMessage(serializePropertyAllResp({{0x101, 7, 100}}));
    EXPECT_TRUE(received.empty());

    // A subsequent valid-sized GET_CONFIG_ALL_RESP still initializes cleanly.
    bridge.onGuestMessage(serializeConfigAllResp({0x101}));
    ASSERT_EQ(received.size(), 2u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest, EnforcesMaxConcurrentSubscribersLimit) {
    // 1. Direct CarVhalEventBridge subscriber limit.
    {
        CarVhalEventBridge bridge([](std::string_view) {});
        std::vector<CarVhalEventBridge::SubscriptionId> ids;
        ids.reserve(CarVhalEventBridge::kMaxSubscribers);
        for (size_t i = 0; i < CarVhalEventBridge::kMaxSubscribers; ++i) {
            auto id = bridge.subscribe([](std::string_view) {});
            ASSERT_NE(id, CarVhalEventBridge::kInvalidSubscriptionId);
            ids.push_back(id);
        }
        EXPECT_EQ(bridge.subscribe([](std::string_view) {}),
                  CarVhalEventBridge::kInvalidSubscriptionId);

        bridge.unsubscribe(ids.back());
        ids.pop_back();
        auto replacement = bridge.subscribe([](std::string_view) {});
        EXPECT_NE(replacement, CarVhalEventBridge::kInvalidSubscriptionId);
        ids.push_back(replacement);

        for (auto id : ids) {
            bridge.unsubscribe(id);
        }
    }

    // 2. End-to-end CarService.receiveCarEvents returns RESOURCE_EXHAUSTED
    //    when kMaxSubscribers streams are already active.
    {
        FakeCarDataBackend backend;
        backend.setAutoRespond(false);
        backend.setGuestConnected(true);

        std::unique_ptr<grpc::Service> service(
                getCarServiceWithAgent(backend.agent()));
        ASSERT_NE(service, nullptr);

        grpc::ServerBuilder builder;
        builder.RegisterService(service.get());
        std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
        ASSERT_NE(server, nullptr);

        auto stub = CarService::NewStub(
                server->InProcessChannel(grpc::ChannelArguments()));
        google::protobuf::Empty empty;

        std::vector<std::unique_ptr<grpc::ClientContext>> contexts;
        std::vector<std::unique_ptr<grpc::ClientReader<CarEvent>>> readers;
        contexts.reserve(CarVhalEventBridge::kMaxSubscribers);
        readers.reserve(CarVhalEventBridge::kMaxSubscribers);
        for (size_t i = 0; i < CarVhalEventBridge::kMaxSubscribers; ++i) {
            auto ctx = std::make_unique<grpc::ClientContext>();
            ctx->set_deadline(std::chrono::system_clock::now() +
                              std::chrono::seconds(5));
            readers.push_back(stub->receiveCarEvents(ctx.get(), empty));
            contexts.push_back(std::move(ctx));
            // Wait per subscriber so each server-side subscribe() registers
            // and increments mNextPropertyRequestSeq deterministically without
            // coalescing onto the previous stream's in-flight command.
            ASSERT_TRUE(backend.waitForSentCommandCount(i + 2));
        }

        grpc::ClientContext overflowCtx;
        overflowCtx.set_deadline(std::chrono::system_clock::now() +
                                 std::chrono::seconds(5));
        auto overflowReader = stub->receiveCarEvents(&overflowCtx, empty);
        CarEvent ev;
        EXPECT_FALSE(overflowReader->Read(&ev));
        EXPECT_EQ(overflowReader->Finish().error_code(),
                  grpc::StatusCode::RESOURCE_EXHAUSTED);

        for (auto& ctx : contexts) {
            ctx->TryCancel();
        }
        server->Shutdown();
    }
}

TEST(CarServiceTest,
     BoundsGlobalPreInitBytesAcrossSubscribersAndSharesPayloads) {
    constexpr int32_t kKeepProp = 0x501;
    constexpr int32_t kDropPropBase = 0x600;
    constexpr size_t kLargePayloadBytes = 3u * 1024u * 1024u;

    auto makeLargeMultiAsync = [&](int32_t dropProp, int32_t tag) {
        EmulatorMessage msg;
        msg.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
        msg.set_status(Status::RESULT_OK);
        auto* vDrop = msg.add_value();
        vDrop->set_prop(dropProp);
        vDrop->set_area_id(0);
        vDrop->add_int32_values(1);
        vDrop->set_timestamp(100);
        auto* vKeep = msg.add_value();
        vKeep->set_prop(kKeepProp);
        vKeep->set_area_id(0);
        vKeep->add_int32_values(tag);
        vKeep->set_bytes_value(std::string(kLargePayloadBytes, 'p'));
        vKeep->set_timestamp(200);
        std::string out;
        EXPECT_TRUE(msg.SerializeToString(&out));
        return out;
    };

    // Part A: 10 uninitialized subscribers sharing the same 3 MiB payload must
    // NOT evict each other (shared PayloadPtr accounts unique RAM once).
    {
        CarVhalEventBridge bridge([](std::string_view) {});
        bridge.onGuestConnectionChanged(true);

        constexpr size_t kNumSubs = 10;
        std::vector<std::vector<EmulatorMessage>> received(kNumSubs);
        std::vector<CarVhalEventBridge::SubscriptionId> ids;
        for (size_t i = 0; i < kNumSubs; ++i) {
            ids.push_back(bridge.subscribe([&received, i](std::string_view raw) {
                received[i].push_back(parseEmulatorMessage(raw));
            }));
        }
        bridge.onGuestMessage(makeLargeMultiAsync(kDropPropBase, 42));
        bridge.onGuestMessage(serializeConfigAllResp({kKeepProp}));
        // Satisfy all kNumSubs property snapshots (the last one covers all).
        for (size_t i = 0; i < kNumSubs; ++i) {
            bridge.onGuestMessage(
                    serializePropertyAllResp({{kKeepProp, 0, 1}}));
        }
        for (size_t i = 0; i < kNumSubs; ++i) {
            ASSERT_EQ(received[i].size(), 3u);
            EXPECT_EQ(received[i][2].msg_type(), MsgType::SET_PROPERTY_ASYNC);
        }
        for (auto id : ids) {
            bridge.unsubscribe(id);
        }
    }

    // Part B: 6 uninitialized subscribers holding distinct ~3 MiB partial-
    // filtered payloads (~18 MiB > kMaxTotalBufferedPreInitBytes = 16 MiB)
    // trigger global eviction of the oldest subscriber's buffered event while
    // staying below each individual subscriber's 4 MiB limit.
    {
        CarVhalEventBridge bridge([](std::string_view) {});
        bridge.onGuestConnectionChanged(true);

        constexpr size_t kNumSubs = 6;
        std::vector<std::vector<EmulatorMessage>> received(kNumSubs);
        std::vector<CarVhalEventBridge::SubscriptionId> ids;
        for (size_t i = 0; i < kNumSubs; ++i) {
            ids.push_back(bridge.subscribe([&received, i](std::string_view raw) {
                received[i].push_back(parseEmulatorMessage(raw));
            }));
        }

        // Send a single ~3 MiB multi-value async message carrying kNumSubs
        // distinct droppable properties plus the large kKeepProp payload.
        EmulatorMessage sharedMulti;
        sharedMulti.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
        sharedMulti.set_status(Status::RESULT_OK);
        for (size_t i = 0; i < kNumSubs; ++i) {
            auto* vDrop = sharedMulti.add_value();
            vDrop->set_prop(kDropPropBase + static_cast<int32_t>(i));
            vDrop->set_area_id(0);
            vDrop->add_int32_values(1);
            vDrop->set_timestamp(100);
        }
        auto* vKeep = sharedMulti.add_value();
        vKeep->set_prop(kKeepProp);
        vKeep->set_area_id(0);
        vKeep->add_int32_values(99);
        vKeep->set_bytes_value(std::string(kLargePayloadBytes, 'p'));
        vKeep->set_timestamp(200);
        std::string rawSharedMulti;
        ASSERT_TRUE(sharedMulti.SerializeToString(&rawSharedMulti));
        bridge.onGuestMessage(rawSharedMulti);

        // Deliver per-subscriber property snapshots in FIFO order; each
        // subscriber partially filters a different droppable property,
        // creating distinct ~3 MiB serialized PayloadPtrs while configSnapshot
        // is still withheld. Once unique pre-init bytes exceed 16 MiB, the
        // global cap evicts sub[0]'s oldest buffered event.
        for (size_t i = 0; i < kNumSubs; ++i) {
            const int32_t dropProp = kDropPropBase + static_cast<int32_t>(i);
            bridge.onGuestMessage(serializePropertyAllResp({{dropProp, 1, 100}}));
        }

        // Complete configSnapshot for all subscribers.
        bridge.onGuestMessage(serializeConfigAllResp({kKeepProp}));

        // Subscriber 0 had its buffered event evicted by the global cap,
        // whereas the newest subscriber retains its ~3 MiB update.
        EXPECT_EQ(received[0].size(), 2u);
        ASSERT_EQ(received[kNumSubs - 1].size(), 3u);
        EXPECT_EQ(received[kNumSubs - 1][2].msg_type(),
                  MsgType::SET_PROPERTY_ASYNC);

        for (auto id : ids) {
            bridge.unsubscribe(id);
        }
    }
}

TEST(CarServiceTest, BoundsCallbackSlotDeliveryQueueWhenCallbackStalls) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::mutex cbMutex;
    std::condition_variable cbCv;
    bool blockFirstAsync = true;
    bool inBlockedCallback = false;
    std::vector<EmulatorMessage> received;

    auto sub = bridge.subscribe([&](std::string_view raw) {
        EmulatorMessage msg = parseEmulatorMessage(raw);
        if (msg.msg_type() == MsgType::SET_PROPERTY_ASYNC) {
            std::unique_lock<std::mutex> lock(cbMutex);
            if (blockFirstAsync) {
                inBlockedCallback = true;
                cbCv.notify_all();
                cbCv.wait(lock, [&]() { return !blockFirstAsync; });
            }
        }
        std::lock_guard<std::mutex> lock(cbMutex);
        received.push_back(std::move(msg));
    });

    bridge.onGuestMessage(serializeConfigAllResp({0x101}));
    bridge.onGuestMessage(serializePropertyAllResp({{0x101, 0, 1}}));

    // Trigger the first live async update on a background thread so it stalls
    // inside CallbackSlot::flush().
    std::thread stalledDelivery([&]() {
        bridge.onGuestMessage(serializeAsyncUpdate(0x101, 1, 10));
    });

    {
        std::unique_lock<std::mutex> lock(cbMutex);
        ASSERT_TRUE(cbCv.wait_for(lock, std::chrono::seconds(2),
                                  [&]() { return inBlockedCallback; }));
    }

    // While the callback is stalled, push more than kMaxCallbackQueueMessages
    // live async updates; oldest queued updates must be evicted.
    constexpr size_t kOverflowUpdates =
            CarVhalEventBridge::kMaxCallbackQueueMessages + 50;
    for (size_t i = 0; i < kOverflowUpdates; ++i) {
        bridge.onGuestMessage(serializeAsyncUpdate(
                0x101, static_cast<int32_t>(i + 2),
                static_cast<int64_t>(i + 20)));
    }

    {
        std::lock_guard<std::mutex> lock(cbMutex);
        blockFirstAsync = false;
    }
    cbCv.notify_all();
    stalledDelivery.join();

    // Expect: 2 snapshots + 1 stalled async + kMaxCallbackQueueMessages queued,
    // with the newest update retained at the back.
    ASSERT_EQ(received.size(),
              3u + CarVhalEventBridge::kMaxCallbackQueueMessages);
    EXPECT_EQ(received.back().value(0).int32_values(0),
              static_cast<int32_t>(kOverflowUpdates + 1));

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     PartialMultiValueAsyncFilterPreservesOuterFieldsAndUnknownFields) {
    CarVhalEventBridge bridge([](std::string_view) {});
    bridge.onGuestConnectionChanged(true);

    std::vector<EmulatorMessage> received;
    auto sub = bridge.subscribe([&received](std::string_view raw) {
        received.push_back(parseEmulatorMessage(raw));
    });

    constexpr int32_t kPropCovered = 0x701;
    constexpr int32_t kPropChanged = 0x702;
    constexpr int32_t kPropUnknownDiff = 0x703;

    // Multi-value SET_PROPERTY_ASYNC with outer fields and unknown fields.
    EmulatorMessage asyncMsg;
    asyncMsg.set_msg_type(MsgType::SET_PROPERTY_ASYNC);
    asyncMsg.set_status(Status::RESULT_OK);
    asyncMsg.set_debug_result("outer-field-preserved");
    asyncMsg.mutable_unknown_fields()->AddVarint(99, 12345);

    // Value 0: identical known + unknown fields to snapshot -> dropped.
    auto* v0 = asyncMsg.add_value();
    v0->set_prop(kPropCovered);
    v0->set_area_id(0);
    v0->add_int32_values(10);
    v0->set_timestamp(100);
    v0->mutable_unknown_fields()->AddVarint(77, 888);

    // Value 1: newer value -> kept.
    auto* v1 = asyncMsg.add_value();
    v1->set_prop(kPropChanged);
    v1->set_area_id(0);
    v1->add_int32_values(20);
    v1->set_timestamp(100);

    // Value 2: identical known fields, DIFFERENT unknown field -> kept.
    auto* v2 = asyncMsg.add_value();
    v2->set_prop(kPropUnknownDiff);
    v2->set_area_id(0);
    v2->add_int32_values(30);
    v2->set_timestamp(100);
    v2->mutable_unknown_fields()->AddVarint(77, 999);

    std::string rawAsync;
    ASSERT_TRUE(asyncMsg.SerializeToString(&rawAsync));
    bridge.onGuestMessage(rawAsync);

    // Snapshot matches v0 exactly (including unknown field 77=888), differs on
    // v1's known value, and differs on v2's unknown field (77=111 vs 999).
    EmulatorMessage snapMsg;
    snapMsg.set_msg_type(MsgType::GET_PROPERTY_ALL_RESP);
    snapMsg.set_status(Status::RESULT_OK);

    auto* s0 = snapMsg.add_value();
    s0->set_prop(kPropCovered);
    s0->set_area_id(0);
    s0->add_int32_values(10);
    s0->set_timestamp(100);
    s0->mutable_unknown_fields()->AddVarint(77, 888);

    auto* s1 = snapMsg.add_value();
    s1->set_prop(kPropChanged);
    s1->set_area_id(0);
    s1->add_int32_values(15);
    s1->set_timestamp(100);

    auto* s2 = snapMsg.add_value();
    s2->set_prop(kPropUnknownDiff);
    s2->set_area_id(0);
    s2->add_int32_values(30);
    s2->set_timestamp(100);
    s2->mutable_unknown_fields()->AddVarint(77, 111);

    std::string rawSnap;
    ASSERT_TRUE(snapMsg.SerializeToString(&rawSnap));
    bridge.onGuestMessage(rawSnap);
    bridge.onGuestMessage(
            serializeConfigAllResp({kPropCovered, kPropChanged, kPropUnknownDiff}));

    ASSERT_EQ(received.size(), 3u);
    EXPECT_EQ(received[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(received[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);
    const EmulatorMessage& filtered = received[2];
    EXPECT_EQ(filtered.msg_type(), MsgType::SET_PROPERTY_ASYNC);
    EXPECT_EQ(filtered.debug_result(), "outer-field-preserved");
    ASSERT_EQ(filtered.unknown_fields().field_count(), 1);
    EXPECT_EQ(filtered.unknown_fields().field(0).number(), 99);
    EXPECT_EQ(filtered.unknown_fields().field(0).varint(), 12345u);
    ASSERT_EQ(filtered.value_size(), 2);
    EXPECT_EQ(filtered.value(0).prop(), kPropChanged);
    EXPECT_EQ(filtered.value(0).int32_values(0), 20);
    EXPECT_EQ(filtered.value(1).prop(), kPropUnknownDiff);
    ASSERT_EQ(filtered.value(1).unknown_fields().field_count(), 1);
    EXPECT_EQ(filtered.value(1).unknown_fields().field(0).varint(), 999u);

    bridge.unsubscribe(sub);
}

TEST(CarServiceTest,
     SharedPreSnapshotAnalysisCacheIsolatesPerSubscriberSurvivedKeys) {
    // Use a null sendToGuest so mPendingPropertyOrigins remains empty and an
    // unsolicited GET_PROPERTY_ALL_RESP initializes both sub1 and sub2 in the
    // same handlePropertyAllRespLocked() call, exercising the shared
    // PreSnapshotAnalysisCache when sub1 and sub2 have different survivedKeys.
    CarVhalEventBridge bridge(CarVhalEventBridge::SendToGuestCallback{});
    bridge.onGuestConnectionChanged(true);

    constexpr int32_t kProp = 0x801;
    std::vector<EmulatorMessage> sub1Events;
    std::vector<EmulatorMessage> sub2Events;

    auto sub1 = bridge.subscribe([&sub1Events](std::string_view raw) {
        sub1Events.push_back(parseEmulatorMessage(raw));
    });
    // Only sub1 observes kProp changing to 20 before sub2 subscribes.
    bridge.onGuestMessage(serializeAsyncUpdate(kProp, 20, 0));

    auto sub2 = bridge.subscribe([&sub2Events](std::string_view raw) {
        sub2Events.push_back(parseEmulatorMessage(raw));
    });
    // Both sub1 and sub2 share the exact same reverting async payload kProp=10.
    bridge.onGuestMessage(serializeAsyncUpdate(kProp, 10, 0));

    // Snapshot has kProp=10:
    // - sub1 saw 20 -> 10, so BOTH 20 and 10 must survive for sub1.
    // - sub2 only saw 10 (covered by snapshot), so 10 must be dropped for sub2.
    bridge.onGuestMessage(serializePropertyAllResp({{kProp, 10, 100}}));
    bridge.onGuestMessage(serializeConfigAllResp({kProp}));

    ASSERT_EQ(sub1Events.size(), 4u);
    EXPECT_EQ(sub1Events[2].value(0).int32_values(0), 20);
    EXPECT_EQ(sub1Events[3].value(0).int32_values(0), 10);

    ASSERT_EQ(sub2Events.size(), 2u);
    EXPECT_EQ(sub2Events[0].msg_type(), MsgType::GET_CONFIG_ALL_RESP);
    EXPECT_EQ(sub2Events[1].msg_type(), MsgType::GET_PROPERTY_ALL_RESP);

    bridge.unsubscribe(sub1);
    bridge.unsubscribe(sub2);
}

}  // namespace
}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
