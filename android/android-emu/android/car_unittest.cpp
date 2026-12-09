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
#include "android/car.h"

#include <gtest/gtest.h>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "aemu/base/files/MemStream.h"
#include "android/base/testing/TestLooper.h"
#include "android/car-cluster.h"
#include "android/emulation/SerialLine.h"
#include "android/emulation/android_qemud.h"
#include "android/emulation/testing/FakeGuestPipe.h"
#include "android/emulation/testing/TestVmLock.h"
#include "host-common/AndroidPipe.h"
#include "host-common/VmLock.h"
#include "host-common/android_pipe_base.h"
#include "host-common/android_pipe_device.h"

extern "C" {
int qemud_multiplexer_connect(QemudMultiplexer* m,
                              const char* service_name,
                              int channel_id);
void qemud_multiplexer_serial_recv(void* opaque,
                                   int channel,
                                   uint8_t* msg,
                                   int msglen);
void qemud_multiplexer_disconnect(QemudMultiplexer* m, int channel);
}

namespace android {

namespace {

void recordCallbackA(const char* msg, int len, void* context) {
    auto* out = static_cast<std::string*>(context);
    out->assign(msg, len);
}

void recordCallbackB(const char* msg, int len, void* context) {
    auto* out = static_cast<std::string*>(context);
    out->assign(msg, len);
}

void recordConnStateA(bool connected, void* context) {
    auto* events = static_cast<std::vector<bool>*>(context);
    events->push_back(connected);
}

void recordConnStateB(bool connected, void* context) {
    auto* events = static_cast<std::vector<bool>*>(context);
    events->push_back(connected);
}

struct PeerUnregisterConnContext {
    int calls = 0;
    car_connection_callback_t peerFunc = nullptr;
    void* peerContext = nullptr;
};

void unregisterPeerOnConnect(bool /*connected*/, void* context) {
    auto* ctx = static_cast<PeerUnregisterConnContext*>(context);
    ++ctx->calls;
    unregister_car_connection_callback(ctx->peerFunc, ctx->peerContext);
}

struct PeerUnregisterDataContext {
    int calls = 0;
    car_callback_t peerFunc = nullptr;
    void* peerContext = nullptr;
    bool unregisterSend = false;
};

void unregisterPeerOnData(const char* /*msg*/, int /*len*/, void* context) {
    auto* ctx = static_cast<PeerUnregisterDataContext*>(context);
    ++ctx->calls;
    if (ctx->unregisterSend) {
        unregister_car_send_callback(ctx->peerFunc, ctx->peerContext);
    } else {
        unregister_car_callback(ctx->peerFunc, ctx->peerContext);
    }
}

struct SendActionContext {
    int calls = 0;
    std::function<void()> action;
};

void invokeActionOnSend(const char* /*msg*/, int /*len*/, void* context) {
    auto* ctx = static_cast<SendActionContext*>(context);
    ++ctx->calls;
    if (ctx->action) {
        ctx->action();
    }
}

struct ReentrantConnActionContext {
    std::vector<bool> events;
    std::function<void(bool)> onEvent;
};

void invokeActionOnConnState(bool connected, void* context) {
    auto* ctx = static_cast<ReentrantConnActionContext*>(context);
    ctx->events.push_back(connected);
    if (ctx->onEvent) {
        auto action = std::exchange(ctx->onEvent, nullptr);
        action(connected);
    }
}

void countDataCalls(const char* /*msg*/, int /*len*/, void* context) {
    ++(*static_cast<int*>(context));
}

void failIfConnCallbackInvoked(bool /*connected*/, void* /*context*/) {
    ADD_FAILURE() << "Unexpected connection callback invocation";
}

void failIfDataCallbackInvoked(const char* /*msg*/,
                               int /*len*/,
                               void* /*context*/) {
    ADD_FAILURE() << "Unexpected data/send callback invocation";
}

using android::testing::drainThreadLooper;
using android::testing::FakeGuestPipe;
using android::testing::ScopeCleanup;
using android::testing::VsockLikeGuestPipe;

class RecordingCarSerialLine : public SerialLine {
public:
    void addHandlers(void* /*opaque*/,
                     CanReadFunc /*canReadFunc*/,
                     ReadFunc /*readFunc*/) override {}

    int write(const uint8_t* data, int len) override {
        if (data != nullptr && len > 0) {
            mWritten.append(reinterpret_cast<const char*>(data),
                            static_cast<size_t>(len));
        }
        return len;
    }

    void clear() { mWritten.clear(); }
    const std::string& written() const { return mWritten; }

    CSerialLine* cHandle() {
#ifdef _MSC_VER
        void* raw = static_cast<SerialLine*>(this);
        return static_cast<CSerialLine*>(raw);
#else
        return this;
#endif
    }

private:
    std::string mWritten;
};

RecordingCarSerialLine& getCarTestSerialLine() {
    static RecordingCarSerialLine* const kSerial = new RecordingCarSerialLine();
    return *kSerial;
}

class CarPipeTest : public ::testing::Test {
protected:
    void SetUp() override {
        AndroidPipe::Service::resetAll();
        AndroidPipe::initThreadingForTest(&mTestLock, &mTestLooper);
        mVmLock.emplace();
        android_qemud_init(getCarTestSerialLine().cHandle());
        android_car_init();
    }

    void TearDown() override {
        drainThreadLooper();
        AndroidPipe::Service::resetAll();
        mVmLock.reset();
        mTestLock.release();
        AndroidPipe::initThreading(VmLock::get());
    }

    TestVmLock mTestLock;
    base::TestLooper mTestLooper;
    std::optional<ScopedVmLock> mVmLock;
};

}  // namespace

TEST(CarVmLock, SendCarAndClusterDataAcquireVmLock) {
    VmLock* prev = VmLock::set(nullptr);
    EXPECT_FALSE(VmLock::hasInstance());
    register_car_callback(nullptr, nullptr);
    unregister_car_callback(nullptr, nullptr);
    register_car_connection_callback(nullptr, nullptr);
    unregister_car_connection_callback(nullptr, nullptr);
    register_car_send_callback(nullptr, nullptr);
    unregister_car_send_callback(nullptr, nullptr);
    set_car_cluster_call_back(nullptr);
    EXPECT_FALSE(VmLock::hasInstance());
    VmLock::set(prev);

    TestVmLock testLock;
    EXPECT_EQ(0, testLock.mLockCount);
    EXPECT_EQ(0, testLock.mUnlockCount);

    const char kDummyMsg[] = "test";
    android_send_car_data(kDummyMsg, sizeof(kDummyMsg));
    EXPECT_EQ(1, testLock.mLockCount);
    EXPECT_EQ(1, testLock.mUnlockCount);

    register_car_callback(nullptr, nullptr);
    EXPECT_EQ(2, testLock.mLockCount);
    EXPECT_EQ(2, testLock.mUnlockCount);

    unregister_car_callback(nullptr, nullptr);
    EXPECT_EQ(3, testLock.mLockCount);
    EXPECT_EQ(3, testLock.mUnlockCount);

    register_car_connection_callback(nullptr, nullptr);
    EXPECT_EQ(4, testLock.mLockCount);
    EXPECT_EQ(4, testLock.mUnlockCount);

    unregister_car_connection_callback(nullptr, nullptr);
    EXPECT_EQ(5, testLock.mLockCount);
    EXPECT_EQ(5, testLock.mUnlockCount);

    register_car_send_callback(nullptr, nullptr);
    EXPECT_EQ(6, testLock.mLockCount);
    EXPECT_EQ(6, testLock.mUnlockCount);

    unregister_car_send_callback(nullptr, nullptr);
    EXPECT_EQ(7, testLock.mLockCount);
    EXPECT_EQ(7, testLock.mUnlockCount);

    android_send_car_cluster_data(reinterpret_cast<const uint8_t*>(kDummyMsg),
                                  sizeof(kDummyMsg));
    EXPECT_EQ(8, testLock.mLockCount);
    EXPECT_EQ(8, testLock.mUnlockCount);

    set_car_cluster_call_back(nullptr);
    EXPECT_EQ(9, testLock.mLockCount);
    EXPECT_EQ(9, testLock.mUnlockCount);
}

TEST(CarCallbackTest, MultipleListenersAndUnregister) {
    TestVmLock testLock;
    android_car_init();

    std::string receivedA;
    std::string receivedB;
    bool connected = false;
    ScopeCleanup cleanup([&]() {
        unregister_car_callback(&recordCallbackA, &receivedA);
        unregister_car_callback(&recordCallbackB, &receivedB);
        if (connected) {
            qemud_multiplexer_disconnect(qemud_multiplexer, 1);
        }
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer, "car", 1));
    connected = true;
    register_car_callback(&recordCallbackA, &receivedA);
    register_car_callback(&recordCallbackB, &receivedB);

    // _hwCar_connect enables 4-hex-char framing on the QEMUD client.
    uint8_t framedMsg1[] = "0005hello";
    qemud_multiplexer_serial_recv(qemud_multiplexer, 1, framedMsg1,
                                  sizeof(framedMsg1) - 1);
    EXPECT_EQ("hello", receivedA);
    EXPECT_EQ("hello", receivedB);

    unregister_car_callback(&recordCallbackA, &receivedA);
    uint8_t framedMsg2[] = "0005world";
    qemud_multiplexer_serial_recv(qemud_multiplexer, 1, framedMsg2,
                                  sizeof(framedMsg2) - 1);
    EXPECT_EQ("hello", receivedA);
    EXPECT_EQ("world", receivedB);
}

TEST(CarCallbackTest, ConnectionCallbacksTrackConnectReconnectAndDisconnect) {
    TestVmLock testLock;
    android_car_init();

    std::vector<bool> events;
    std::vector<bool> lateEvents;
    int activeChannel = -1;
    ScopeCleanup cleanup([&]() {
        unregister_car_connection_callback(&recordConnStateA, &events);
        unregister_car_connection_callback(&recordConnStateB, &lateEvents);
        if (activeChannel > 0) {
            qemud_multiplexer_disconnect(qemud_multiplexer, activeChannel);
        }
    });

    register_car_connection_callback(&recordConnStateA, &events);
    // Not connected yet: no immediate callback.
    EXPECT_TRUE(events.empty());

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer, "car", 2));
    activeChannel = 2;
    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);

    // Late registration while already connected fires immediately with true.
    register_car_connection_callback(&recordConnStateB, &lateEvents);
    ASSERT_EQ(1u, lateEvents.size());
    EXPECT_TRUE(lateEvents[0]);

    // Disconnecting and reconnecting notifies all registered listeners.
    qemud_multiplexer_disconnect(qemud_multiplexer, 2);
    activeChannel = -1;
    ASSERT_EQ(2u, events.size());
    EXPECT_FALSE(events[1]);
    ASSERT_EQ(2u, lateEvents.size());
    EXPECT_FALSE(lateEvents[1]);

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer, "car", 3));
    activeChannel = 3;
    ASSERT_EQ(3u, events.size());
    EXPECT_TRUE(events[2]);
    ASSERT_EQ(3u, lateEvents.size());
    EXPECT_TRUE(lateEvents[2]);

    qemud_multiplexer_disconnect(qemud_multiplexer, 3);
    activeChannel = -1;
    ASSERT_EQ(4u, events.size());
    EXPECT_FALSE(events[3]);
    ASSERT_EQ(4u, lateEvents.size());
    EXPECT_FALSE(lateEvents[3]);

    // Unregistering stops notifications for the removed listener while other
    // registered listeners continue to receive connect/disconnect updates.
    unregister_car_connection_callback(&recordConnStateA, &events);
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer, "car", 4));
    activeChannel = 4;
    EXPECT_EQ(4u, events.size());
    ASSERT_EQ(5u, lateEvents.size());
    EXPECT_TRUE(lateEvents[4]);

    qemud_multiplexer_disconnect(qemud_multiplexer, 4);
    activeChannel = -1;
    EXPECT_EQ(4u, events.size());
    ASSERT_EQ(6u, lateEvents.size());
    EXPECT_FALSE(lateEvents[5]);
}

TEST_F(CarPipeTest, DeferredCloseOfReplacedPipeClientDoesNotCloseNewClient) {
    std::vector<bool> events;
    std::string lastMsg;
    FakeGuestPipe pipe1(1);
    FakeGuestPipe pipe2(2);

    ScopeCleanup cleanup([&]() {
        pipe1.closeFromGuest();
        pipe2.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA, &events);
        unregister_car_callback(&recordCallbackA, &lastMsg);
    });

    register_car_connection_callback(&recordConnStateA, &events);
    register_car_callback(&recordCallbackA, &lastMsg);

    ASSERT_TRUE(pipe1.connect("qemud:car"));
    drainThreadLooper();
    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);

    // Connect replacement pipe client before guest closes pipe1.
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    EXPECT_TRUE(pipe1.closedByHost);
    ASSERT_EQ(2u, events.size());
    EXPECT_FALSE(events[1]);
    drainThreadLooper();
    ASSERT_EQ(3u, events.size());
    EXPECT_TRUE(events[2]);

    // Deferred guest close of replaced pipe1 must NOT emit a spurious
    // disconnect or tear down active pipe2.
    pipe1.closeFromGuest();
    EXPECT_EQ(3u, events.size());

    // Active pipe2 must still deliver data and disconnect cleanly afterwards.
    const char framed[] = "0002ok";
    EXPECT_EQ(static_cast<int>(sizeof(framed) - 1),
              pipe2.send(framed, sizeof(framed) - 1));
    EXPECT_EQ("ok", lastMsg);

    pipe2.closeFromGuest();
    ASSERT_EQ(4u, events.size());
    EXPECT_FALSE(events[3]);
}

void sendInitCmdOnConnect(bool connected, void* context) {
    auto* events = static_cast<std::vector<bool>*>(context);
    events->push_back(connected);
    if (connected) {
        const char kInitCmd[] = "init";
        android_send_car_data(kInitCmd, sizeof(kInitCmd) - 1);
    }
}

TEST_F(CarPipeTest,
       SnapshotRestoreDefersConnectCallbackUntilPipeLoadedAndPreservesMessages) {
    std::vector<bool> events;
    FakeGuestPipe preSavePipe(10);
    FakeGuestPipe loadedPipe(11);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        loadedPipe.closeFromGuest();
        unregister_car_connection_callback(&sendInitCmdOnConnect, &events);
    });

    // Connect guest pipe and queue an unread host->guest message ("saved")
    // before saving the snapshot.
    ASSERT_TRUE(preSavePipe.connect("qemud:car"));
    drainThreadLooper();
    const char kSavedMsg[] = "saved";
    android_send_car_data(kSavedMsg, sizeof(kSavedMsg) - 1);

    base::MemStream snapshotStream;
    auto* cStream = reinterpret_cast<::Stream*>(&snapshotStream);
    android_pipe_guest_pre_save(cStream);
    android_pipe_guest_save(preSavePipe.internalPipe, cStream);
    android_pipe_guest_post_save(cStream);

    preSavePipe.closeFromGuest();

    // Register a listener BEFORE snapshot restore that immediately sends "init"
    // from inside car_connection_callback_t(true).
    register_car_connection_callback(&sendInitCmdOnConnect, &events);
    EXPECT_TRUE(events.empty());

    char forceClose = 0;
    android_pipe_guest_pre_load(cStream);
    loadedPipe.internalPipe =
            android_pipe_guest_load(cStream, &loadedPipe, &forceClose);
    ASSERT_NE(loadedPipe.internalPipe, nullptr);
    EXPECT_EQ(forceClose, 0);
    android_pipe_guest_post_load(cStream);
    drainThreadLooper();
    if (!mTestLooper.activeTimers().empty()) {
        mTestLooper.runOneIterationWithDeadlineMs(mTestLooper.nowMs());
    }

    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);
    EXPECT_NE(0u, loadedPipe.wakeFlags & PIPE_WAKE_READ);

    // Both the pre-snapshot queued message ("0005saved") and the post-restore
    // connection-callback message ("0004init") must be preserved in order.
    EXPECT_EQ("0005saved0004init", loadedPipe.recvAll());
}

TEST_F(CarPipeTest, SendCallbacksObserveOutboundMessagesOnlyWhenConnected) {
    std::string observedA;
    std::string observedB;
    FakeGuestPipe pipe(20);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_send_callback(&recordCallbackA, &observedA);
        unregister_car_send_callback(&recordCallbackB, &observedB);
    });

    register_car_send_callback(&recordCallbackA, &observedA);
    register_car_send_callback(&recordCallbackB, &observedB);

    // No guest connected: android_send_car_data drops without invoking
    // send observers.
    const char kDropped[] = "drop";
    android_send_car_data(kDropped, sizeof(kDropped) - 1);
    EXPECT_TRUE(observedA.empty());
    EXPECT_TRUE(observedB.empty());

    ASSERT_TRUE(pipe.connect("qemud:car"));
    // Before deferred ready runs, android_send_car_data must drop without
    // invoking send observers or queuing onto the unbound pipe.
    android_send_car_data(kDropped, sizeof(kDropped) - 1);
    EXPECT_TRUE(observedA.empty());
    EXPECT_TRUE(observedB.empty());
    EXPECT_TRUE(pipe.recvAll().empty());

    drainThreadLooper();
    const char kPing[] = "ping";
    android_send_car_data(kPing, sizeof(kPing) - 1);
    EXPECT_EQ("ping", observedA);
    EXPECT_EQ("ping", observedB);
    EXPECT_EQ("0004ping", pipe.recvAll());

    unregister_car_send_callback(&recordCallbackA, &observedA);
    observedA.clear();
    observedB.clear();

    const char kPong[] = "pong";
    android_send_car_data(kPong, sizeof(kPong) - 1);
    EXPECT_TRUE(observedA.empty());
    EXPECT_EQ("pong", observedB);
    EXPECT_EQ("0004pong", pipe.recvAll());
}

TEST_F(CarPipeTest,
       ConnectionAndSendCallbacksSupportSameFunctionWithDistinctContexts) {
    std::vector<bool> connEvents1;
    std::vector<bool> connEvents2;
    std::string sent1;
    std::string sent2;
    FakeGuestPipe pipe(21);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA, &connEvents1);
        unregister_car_connection_callback(&recordConnStateA, &connEvents2);
        unregister_car_send_callback(&recordCallbackA, &sent1);
        unregister_car_send_callback(&recordCallbackA, &sent2);
    });

    // Register two distinct contexts with the same static callback function
    // pointer; the second registration must not evict the first.
    register_car_connection_callback(&recordConnStateA, &connEvents1);
    register_car_connection_callback(&recordConnStateA, &connEvents2);
    register_car_send_callback(&recordCallbackA, &sent1);
    register_car_send_callback(&recordCallbackA, &sent2);

    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();
    ASSERT_EQ(1u, connEvents1.size());
    EXPECT_TRUE(connEvents1[0]);
    ASSERT_EQ(1u, connEvents2.size());
    EXPECT_TRUE(connEvents2[0]);

    const char kMsg1[] = "first";
    android_send_car_data(kMsg1, sizeof(kMsg1) - 1);
    EXPECT_EQ("first", sent1);
    EXPECT_EQ("first", sent2);

    // Unregistering context 1 must leave context 2 active.
    unregister_car_connection_callback(&recordConnStateA, &connEvents1);
    unregister_car_send_callback(&recordCallbackA, &sent1);
    sent1.clear();
    sent2.clear();

    const char kMsg2[] = "second";
    android_send_car_data(kMsg2, sizeof(kMsg2) - 1);
    EXPECT_TRUE(sent1.empty());
    EXPECT_EQ("second", sent2);

    pipe.closeFromGuest();
    EXPECT_EQ(1u, connEvents1.size());
    ASSERT_EQ(2u, connEvents2.size());
    EXPECT_FALSE(connEvents2[1]);
}

TEST_F(CarPipeTest,
       DuplicateConnectionCallbackRegistrationDoesNotRefireWhileConnected) {
    std::vector<bool> events;
    FakeGuestPipe pipe(22);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA, &events);
    });

    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();

    // First registration while already connected fires immediate true once.
    register_car_connection_callback(&recordConnStateA, &events);
    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);

    // Re-registering the same (callback, context) pair is a no-op and must not
    // deliver a duplicate connected=true notification.
    register_car_connection_callback(&recordConnStateA, &events);
    EXPECT_EQ(1u, events.size());

    // After unregistering, registering again while connected fires true once.
    unregister_car_connection_callback(&recordConnStateA, &events);
    register_car_connection_callback(&recordConnStateA, &events);
    ASSERT_EQ(2u, events.size());
    EXPECT_TRUE(events[1]);

    pipe.closeFromGuest();
    ASSERT_EQ(3u, events.size());
    EXPECT_FALSE(events[2]);
}

TEST_F(CarPipeTest,
       UnregisteringPeerListenerDuringDispatchPreventsSubsequentInvocation) {
    std::vector<bool> connEventsB;
    PeerUnregisterConnContext connCtxA{0, &recordConnStateB, &connEventsB};
    std::string sentB;
    PeerUnregisterDataContext sendCtxA{0, &recordCallbackB, &sentB,
                                       /*unregisterSend=*/true};
    std::string recvB;
    PeerUnregisterDataContext recvCtxA{0, &recordCallbackB, &recvB,
                                       /*unregisterSend=*/false};
    FakeGuestPipe pipe(23);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_connection_callback(&unregisterPeerOnConnect, &connCtxA);
        unregister_car_connection_callback(&recordConnStateB, &connEventsB);
        unregister_car_send_callback(&unregisterPeerOnData, &sendCtxA);
        unregister_car_send_callback(&recordCallbackB, &sentB);
        unregister_car_callback(&unregisterPeerOnData, &recvCtxA);
        unregister_car_callback(&recordCallbackB, &recvB);
    });

    register_car_connection_callback(&unregisterPeerOnConnect, &connCtxA);
    register_car_connection_callback(&recordConnStateB, &connEventsB);
    register_car_send_callback(&unregisterPeerOnData, &sendCtxA);
    register_car_send_callback(&recordCallbackB, &sentB);
    register_car_callback(&unregisterPeerOnData, &recvCtxA);
    register_car_callback(&recordCallbackB, &recvB);

    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();
    EXPECT_EQ(1, connCtxA.calls);
    EXPECT_TRUE(connEventsB.empty());

    const char kPing[] = "ping";
    android_send_car_data(kPing, sizeof(kPing) - 1);
    EXPECT_EQ(1, sendCtxA.calls);
    EXPECT_TRUE(sentB.empty());

    const char kFramed[] = "0002ok";
    EXPECT_EQ(static_cast<int>(sizeof(kFramed) - 1),
              pipe.send(kFramed, sizeof(kFramed) - 1));
    EXPECT_EQ(1, recvCtxA.calls);
    EXPECT_TRUE(recvB.empty());
}

TEST_F(CarPipeTest,
       VirtioVsockStyleConnectAndSnapshotLoadDrainReadyAndSavedMessages) {
    std::vector<bool> events;
    VsockLikeGuestPipe connectPipe;
    VsockLikeGuestPipe loadedPipe;
    VsockLikeGuestPipe abortedPipe;

    ScopeCleanup cleanup([&]() {
        connectPipe.closeFromGuest();
        loadedPipe.closeFromGuest();
        abortedPipe.closeFromGuest();
        unregister_car_connection_callback(&sendInitCmdOnConnect, &events);
    });

    register_car_connection_callback(&sendInitCmdOnConnect, &events);

    // Case 1: Normal connect must defer clie_ready until after ConnectorPipe
    // swaps internalPipe, so signalWake drains the "init" command sent inside
    // car_connection_callback_t(true).
    ASSERT_TRUE(connectPipe.connect("qemud:car"));
    EXPECT_TRUE(events.empty());
    drainThreadLooper();
    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);
    EXPECT_EQ("0004init", connectPipe.hostToGuestBuf);

    // Save a snapshot containing an unread pending message ("saved") without
    // letting signalWake drain it (switch to vtblNoWake like a backpressured
    // stream before save).
    connectPipe.vtbl = VsockLikeGuestPipe::vtblNoWake();
    const char kSavedMsg[] = "saved";
    android_send_car_data(kSavedMsg, sizeof(kSavedMsg) - 1);

    base::MemStream snapshotStream;
    auto* cStream = reinterpret_cast<::Stream*>(&snapshotStream);
    android_pipe_guest_save(connectPipe.internalPipe, cStream);
    connectPipe.closeFromGuest();

    // Case 2: VirtIOVSockDev::load() loads with vtblNoWake and without
    // pre_load/post_load, then switches to vtblMain afterward. Deferred ready
    // and wake must run only after vtblMain is active so no wake is dropped.
    events.clear();
    loadedPipe.vtbl = VsockLikeGuestPipe::vtblNoWake();
    char forceClose = 0;
    loadedPipe.internalPipe =
            android_pipe_guest_load(cStream, &loadedPipe, &forceClose);
    ASSERT_NE(loadedPipe.internalPipe, nullptr);
    EXPECT_EQ(forceClose, 0);
    EXPECT_EQ(0, loadedPipe.droppedWakeCount);
    EXPECT_TRUE(events.empty());

    loadedPipe.vtbl = VsockLikeGuestPipe::vtblMain();
    drainThreadLooper();
    ASSERT_EQ(1u, events.size());
    EXPECT_TRUE(events[0]);
    EXPECT_EQ("0005saved0004init", loadedPipe.hostToGuestBuf);
    loadedPipe.closeFromGuest();

    // Case 3: Aborting a loaded stream before the looper runs must cancel its
    // pending ready callback without firing or touching freed memory.
    events.clear();
    snapshotStream.rewind();
    abortedPipe.vtbl = VsockLikeGuestPipe::vtblNoWake();
    abortedPipe.internalPipe =
            android_pipe_guest_load(cStream, &abortedPipe, &forceClose);
    ASSERT_NE(abortedPipe.internalPipe, nullptr);
    abortedPipe.closeFromGuest();
    drainThreadLooper();
    EXPECT_TRUE(events.empty());
}

TEST_F(CarPipeTest, SendCarDataRejectsNullOrNonPositiveLength) {
    std::string observed;
    FakeGuestPipe pipe(30);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_send_callback(&recordCallbackA, &observed);
    });

    register_car_send_callback(&recordCallbackA, &observed);
    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();

    android_send_car_data(nullptr, 4);
    android_send_car_data("abc", 0);
    android_send_car_data("abc", -1);

    EXPECT_TRUE(observed.empty());
    EXPECT_TRUE(pipe.recvAll().empty());
}

TEST_F(CarPipeTest, SendCallbackDisconnectingOrReplacingClientSkipsSend) {
    FakeGuestPipe pipe1(31);
    FakeGuestPipe pipe2(32);
    FakeGuestPipe pipe3(33);
    std::string peerObserved;
    SendActionContext disconnectCtx;
    SendActionContext replaceCtx;

    ScopeCleanup cleanup([&]() {
        pipe1.closeFromGuest();
        pipe2.closeFromGuest();
        pipe3.closeFromGuest();
        unregister_car_send_callback(&invokeActionOnSend, &disconnectCtx);
        unregister_car_send_callback(&invokeActionOnSend, &replaceCtx);
        unregister_car_send_callback(&recordCallbackB, &peerObserved);
    });

    // Case 1: Send callback disconnects the active client; subsequent send
    // callbacks and qemud_client_send() must be skipped.
    ASSERT_TRUE(pipe1.connect("qemud:car"));
    drainThreadLooper();

    disconnectCtx.action = [&]() { pipe1.closeFromGuest(); };
    register_car_send_callback(&invokeActionOnSend, &disconnectCtx);
    register_car_send_callback(&recordCallbackB, &peerObserved);

    const char kDropMsg[] = "drop";
    android_send_car_data(kDropMsg, sizeof(kDropMsg) - 1);
    EXPECT_EQ(1, disconnectCtx.calls);
    EXPECT_TRUE(peerObserved.empty());
    EXPECT_TRUE(pipe1.recvAll().empty());

    unregister_car_send_callback(&invokeActionOnSend, &disconnectCtx);
    unregister_car_send_callback(&recordCallbackB, &peerObserved);

    // Case 2: Send callback replaces the active client with a new pipe client
    // whose deferred ready callback has not yet fired; android_send_car_data()
    // must not bypass notified_connected and send to the unready replacement.
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    drainThreadLooper();

    bool replacementConnected = false;
    replaceCtx.action = [&]() {
        replacementConnected = pipe3.connect("qemud:car");
    };
    register_car_send_callback(&invokeActionOnSend, &replaceCtx);
    register_car_send_callback(&recordCallbackB, &peerObserved);

    android_send_car_data(kDropMsg, sizeof(kDropMsg) - 1);
    EXPECT_EQ(1, replaceCtx.calls);
    EXPECT_TRUE(replacementConnected);
    EXPECT_TRUE(pipe2.closedByHost);
    EXPECT_TRUE(peerObserved.empty());
    EXPECT_TRUE(pipe2.recvAll().empty());
    EXPECT_TRUE(pipe3.recvAll().empty());

    unregister_car_send_callback(&invokeActionOnSend, &replaceCtx);
    drainThreadLooper();

    const char kLiveMsg[] = "live";
    android_send_car_data(kLiveMsg, sizeof(kLiveMsg) - 1);
    EXPECT_EQ("live", peerObserved);
    EXPECT_EQ("0004live", pipe3.recvAll());
}

TEST_F(CarPipeTest, PreReadyRegistrationAndUnreadyClientReplacement) {
    std::vector<bool> eventsBeforeConnect;
    std::vector<bool> eventsPreReady;
    FakeGuestPipe pipe1(40);
    FakeGuestPipe pipe2(41);

    ScopeCleanup cleanup([&]() {
        pipe1.closeFromGuest();
        pipe2.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA,
                                           &eventsBeforeConnect);
        unregister_car_connection_callback(&recordConnStateB, &eventsPreReady);
    });

    register_car_connection_callback(&recordConnStateA, &eventsBeforeConnect);

    ASSERT_TRUE(pipe1.connect("qemud:car"));
    // Registering during the pre-ready pipe window must not fire immediate
    // connected=true before deferred ready runs.
    register_car_connection_callback(&recordConnStateB, &eventsPreReady);
    EXPECT_TRUE(eventsBeforeConnect.empty());
    EXPECT_TRUE(eventsPreReady.empty());

    // Replacing an unready pipe client (was_notified == false) must close the
    // old pipe without emitting a spurious connected=false notification.
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    EXPECT_TRUE(pipe1.closedByHost);
    EXPECT_TRUE(eventsBeforeConnect.empty());
    EXPECT_TRUE(eventsPreReady.empty());

    drainThreadLooper();
    ASSERT_EQ(1u, eventsBeforeConnect.size());
    EXPECT_TRUE(eventsBeforeConnect[0]);
    ASSERT_EQ(1u, eventsPreReady.size());
    EXPECT_TRUE(eventsPreReady[0]);

    // Closing the replaced unready pipe must not emit disconnect.
    pipe1.closeFromGuest();
    EXPECT_EQ(1u, eventsBeforeConnect.size());
    EXPECT_EQ(1u, eventsPreReady.size());

    // Closing the active replacement pipe emits disconnect once.
    pipe2.closeFromGuest();
    ASSERT_EQ(2u, eventsBeforeConnect.size());
    EXPECT_FALSE(eventsBeforeConnect[1]);
    ASSERT_EQ(2u, eventsPreReady.size());
    EXPECT_FALSE(eventsPreReady[1]);
}

TEST_F(CarPipeTest, WildcardUnregisterRemovesAllContextsForCallback) {
    std::vector<bool> connEvents1;
    std::vector<bool> connEvents2;
    std::vector<bool> connEventsOther;
    std::string sent1;
    std::string sent2;
    std::string sentOther;
    FakeGuestPipe pipe(42);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA, nullptr);
        unregister_car_connection_callback(&recordConnStateB, &connEventsOther);
        unregister_car_send_callback(&recordCallbackA, nullptr);
        unregister_car_send_callback(&recordCallbackB, &sentOther);
    });

    register_car_connection_callback(&recordConnStateA, &connEvents1);
    register_car_connection_callback(&recordConnStateA, &connEvents2);
    register_car_connection_callback(&recordConnStateB, &connEventsOther);
    register_car_send_callback(&recordCallbackA, &sent1);
    register_car_send_callback(&recordCallbackA, &sent2);
    register_car_send_callback(&recordCallbackB, &sentOther);

    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();
    EXPECT_EQ((std::vector<bool>{true}), connEvents1);
    EXPECT_EQ((std::vector<bool>{true}), connEvents2);
    EXPECT_EQ((std::vector<bool>{true}), connEventsOther);

    const char kMsg1[] = "one";
    android_send_car_data(kMsg1, sizeof(kMsg1) - 1);
    EXPECT_EQ("one", sent1);
    EXPECT_EQ("one", sent2);
    EXPECT_EQ("one", sentOther);

    // Passing context == nullptr removes every entry matching the function
    // pointer while preserving other callbacks.
    unregister_car_connection_callback(&recordConnStateA, nullptr);
    unregister_car_send_callback(&recordCallbackA, nullptr);
    sent1.clear();
    sent2.clear();
    sentOther.clear();

    const char kMsg2[] = "two";
    android_send_car_data(kMsg2, sizeof(kMsg2) - 1);
    EXPECT_TRUE(sent1.empty());
    EXPECT_TRUE(sent2.empty());
    EXPECT_EQ("two", sentOther);

    pipe.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{true}), connEvents1);
    EXPECT_EQ((std::vector<bool>{true}), connEvents2);
    EXPECT_EQ((std::vector<bool>{true, false}), connEventsOther);
}

TEST_F(CarPipeTest, DuplicateSendCallbackAndNullArgumentsWhileConnected) {
    std::vector<bool> connEvents;
    int sendCalls = 0;
    FakeGuestPipe pipe(43);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        unregister_car_connection_callback(&recordConnStateA, &connEvents);
        unregister_car_connection_callback(&failIfConnCallbackInvoked, nullptr);
        unregister_car_send_callback(&countDataCalls, &sendCalls);
        unregister_car_send_callback(&failIfDataCallbackInvoked, nullptr);
    });

    ASSERT_TRUE(pipe.connect("qemud:car"));
    drainThreadLooper();

    register_car_connection_callback(&recordConnStateA, &connEvents);
    ASSERT_EQ((std::vector<bool>{true}), connEvents);

    // Duplicate (callback, context) send registration must fire only once per
    // android_send_car_data() call.
    register_car_send_callback(&countDataCalls, &sendCalls);
    register_car_send_callback(&countDataCalls, &sendCalls);

    const char kPing[] = "ping";
    android_send_car_data(kPing, sizeof(kPing) - 1);
    EXPECT_EQ(1, sendCalls);
    EXPECT_EQ("0004ping", pipe.recvAll());

    // Null callback or context arguments while connected must be ignored
    // without invoking callbacks or disturbing valid registrations.
    register_car_connection_callback(nullptr, &connEvents);
    register_car_connection_callback(&failIfConnCallbackInvoked, nullptr);
    register_car_connection_callback(nullptr, nullptr);
    unregister_car_connection_callback(nullptr, &connEvents);
    unregister_car_connection_callback(nullptr, nullptr);

    register_car_send_callback(nullptr, &sendCalls);
    register_car_send_callback(&failIfDataCallbackInvoked, nullptr);
    register_car_send_callback(nullptr, nullptr);
    unregister_car_send_callback(nullptr, &sendCalls);
    unregister_car_send_callback(nullptr, nullptr);

    const char kPong[] = "pong";
    android_send_car_data(kPong, sizeof(kPong) - 1);
    EXPECT_EQ(2, sendCalls);
    EXPECT_EQ("0004pong", pipe.recvAll());

    // A single unregister removes the deduplicated send callback completely.
    unregister_car_send_callback(&countDataCalls, &sendCalls);
    const char kDone[] = "done";
    android_send_car_data(kDone, sizeof(kDone) - 1);
    EXPECT_EQ(2, sendCalls);
    EXPECT_EQ("0004done", pipe.recvAll());

    pipe.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{true, false}), connEvents);
}

TEST_F(CarPipeTest, ReentrantConnectionTransitionStopsStaleOuterNotification) {
    ReentrantConnActionContext ctxA;
    std::vector<bool> eventsB;
    FakeGuestPipe pipe1(44);
    FakeGuestPipe pipe2(45);
    FakeGuestPipe pipe3(46);
    FakeGuestPipe pipe4(47);
    int serialChannel = -1;

    ScopeCleanup cleanup([&]() {
        ctxA.onEvent = nullptr;
        pipe1.closeFromGuest();
        pipe2.closeFromGuest();
        pipe3.closeFromGuest();
        pipe4.closeFromGuest();
        if (serialChannel > 0) {
            qemud_multiplexer_disconnect(qemud_multiplexer, serialChannel);
            serialChannel = -1;
        }
        unregister_car_connection_callback(&invokeActionOnConnState, &ctxA);
        unregister_car_connection_callback(&recordConnStateB, &eventsB);
    });

    register_car_connection_callback(&invokeActionOnConnState, &ctxA);
    register_car_connection_callback(&recordConnStateB, &eventsB);

    // Case 1: Listener A disconnects inside connected=true. The outer loop
    // must stop instead of notifying listener B with a stale connected=true.
    ctxA.onEvent = [&](bool connected) {
        if (connected) {
            pipe1.closeFromGuest();
        }
    };
    ASSERT_TRUE(pipe1.connect("qemud:car"));
    drainThreadLooper();
    EXPECT_EQ((std::vector<bool>{true, false}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false}), eventsB);

    // Case 2: Listener A replaces the active client with an unready pipe client
    // inside connected=true. Listener B must not see a stale connected=true
    // before the replacement pipe finishes becoming ready.
    ctxA.events.clear();
    eventsB.clear();
    bool replacementConnected = false;
    ctxA.onEvent = [&](bool connected) {
        if (connected) {
            replacementConnected = pipe3.connect("qemud:car");
        }
    };
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    drainThreadLooper();
    EXPECT_TRUE(replacementConnected);
    EXPECT_TRUE(pipe2.closedByHost);
    EXPECT_EQ((std::vector<bool>{true, false, true}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false, true}), eventsB);
    pipe2.closeFromGuest();
    pipe3.closeFromGuest();

    // Case 3: Listener A triggers a synchronous serial reconnect inside
    // connected=false. The outer disconnect loop must stop instead of notifying
    // listener B with a stale connected=false after the reconnect succeeded.
    ctxA.events.clear();
    eventsB.clear();
    ASSERT_TRUE(pipe4.connect("qemud:car"));
    drainThreadLooper();
    ASSERT_EQ((std::vector<bool>{true}), ctxA.events);
    ASSERT_EQ((std::vector<bool>{true}), eventsB);

    int reconnectRet = -1;
    ctxA.onEvent = [&](bool connected) {
        if (!connected) {
            reconnectRet =
                    qemud_multiplexer_connect(qemud_multiplexer, "car", 5);
            if (reconnectRet == 0) {
                serialChannel = 5;
            }
        }
    };
    pipe4.closeFromGuest();
    EXPECT_EQ(0, reconnectRet);
    EXPECT_EQ((std::vector<bool>{true, false, true}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{true, true}), eventsB);

    qemud_multiplexer_disconnect(qemud_multiplexer, serialChannel);
    serialChannel = -1;
    EXPECT_EQ((std::vector<bool>{true, false, true, false}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{true, true, false}), eventsB);
}

TEST_F(CarPipeTest,
       ReentrantConnectDuringReplacementDisconnectClosesIntermediateClient) {
    ReentrantConnActionContext ctxA;
    std::vector<bool> eventsB;
    std::string receivedData;
    FakeGuestPipe pipe1(48);
    FakeGuestPipe pipeIntermediate(49);
    FakeGuestPipe pipe2(50);
    FakeGuestPipe pipe3(51);
    FakeGuestPipe pipe4(52);
    constexpr int kReentrantSerialChannel = 6;

    ScopeCleanup cleanup([&]() {
        ctxA.onEvent = nullptr;
        pipe1.closeFromGuest();
        pipeIntermediate.closeFromGuest();
        pipe2.closeFromGuest();
        pipe3.closeFromGuest();
        pipe4.closeFromGuest();
        qemud_multiplexer_disconnect(qemud_multiplexer,
                                     kReentrantSerialChannel);
        unregister_car_connection_callback(&invokeActionOnConnState, &ctxA);
        unregister_car_connection_callback(&recordConnStateB, &eventsB);
        unregister_car_callback(&recordCallbackA, &receivedData);
    });

    register_car_connection_callback(&invokeActionOnConnState, &ctxA);
    register_car_connection_callback(&recordConnStateB, &eventsB);
    register_car_callback(&recordCallbackA, &receivedData);

    // Case 1: Re-entrant pipe connect inside the connected=false notification
    // emitted while replacing pipe1 with pipe2. The intermediate pipe client
    // must be closed (and its pending ready canceled) before binding pipe2.
    ASSERT_TRUE(pipe1.connect("qemud:car"));
    drainThreadLooper();
    ASSERT_EQ((std::vector<bool>{true}), ctxA.events);
    ASSERT_EQ((std::vector<bool>{true}), eventsB);

    ctxA.events.clear();
    eventsB.clear();
    bool intermediateConnected = false;
    ctxA.onEvent = [&](bool connected) {
        if (!connected) {
            intermediateConnected = pipeIntermediate.connect("qemud:car");
        }
    };
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    EXPECT_TRUE(pipe1.closedByHost);
    EXPECT_TRUE(intermediateConnected);
    EXPECT_TRUE(pipeIntermediate.closedByHost);
    EXPECT_EQ((std::vector<bool>{false}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false}), eventsB);

    drainThreadLooper();
    EXPECT_EQ((std::vector<bool>{false, true}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false, true}), eventsB);

    // Closing replaced pipe1 and the closed intermediate pipe must not disturb
    // active pipe2 or emit disconnect events.
    pipe1.closeFromGuest();
    pipeIntermediate.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{false, true}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false, true}), eventsB);

    const char kPing[] = "ping";
    android_send_car_data(kPing, sizeof(kPing) - 1);
    EXPECT_EQ("0004ping", pipe2.recvAll());
    EXPECT_TRUE(pipeIntermediate.recvAll().empty());

    pipe2.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{false, true, false}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{false, true, false}), eventsB);

    // Case 2: Re-entrant synchronous serial connect inside the connected=false
    // notification emitted while replacing pipe3 with pipe4. The intermediate
    // serial client must be closed (emitting disconnect:06 and connected=false)
    // rather than orphaned when pipe4 is bound.
    ctxA.events.clear();
    eventsB.clear();
    ASSERT_TRUE(pipe3.connect("qemud:car"));
    drainThreadLooper();
    ASSERT_EQ((std::vector<bool>{true}), ctxA.events);
    ASSERT_EQ((std::vector<bool>{true}), eventsB);

    ctxA.events.clear();
    eventsB.clear();
    getCarTestSerialLine().clear();
    int serialReconnectRet = -1;
    ctxA.onEvent = [&](bool connected) {
        if (!connected) {
            serialReconnectRet = qemud_multiplexer_connect(
                    qemud_multiplexer, "car", kReentrantSerialChannel);
        }
    };
    ASSERT_TRUE(pipe4.connect("qemud:car"));
    EXPECT_TRUE(pipe3.closedByHost);
    EXPECT_EQ(0, serialReconnectRet);
    EXPECT_NE(std::string::npos,
              getCarTestSerialLine().written().find("disconnect:06"));
    EXPECT_EQ((std::vector<bool>{false, true, false}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{true, false}), eventsB);

    // The closed intermediate serial channel must no longer deliver data.
    uint8_t staleSerialFrame[] = "0005stale";
    qemud_multiplexer_serial_recv(
            qemud_multiplexer, kReentrantSerialChannel, staleSerialFrame,
            static_cast<int>(sizeof(staleSerialFrame) - 1));
    EXPECT_TRUE(receivedData.empty());

    drainThreadLooper();
    EXPECT_EQ((std::vector<bool>{false, true, false, true}), ctxA.events);
    EXPECT_EQ((std::vector<bool>{true, false, true}), eventsB);

    pipe3.closeFromGuest();
    const char kLive[] = "live";
    android_send_car_data(kLive, sizeof(kLive) - 1);
    EXPECT_EQ("0004live", pipe4.recvAll());

    pipe4.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{false, true, false, true, false}),
              ctxA.events);
    EXPECT_EQ((std::vector<bool>{true, false, true, false}), eventsB);
}

TEST_F(CarPipeTest, VsockStyleReplacementTearsDownOldClientWithoutGuestClose) {
    std::vector<bool> events;
    VsockLikeGuestPipe pipe1;
    VsockLikeGuestPipe pipe2;
    void* savedPipe1Internal = nullptr;

    ScopeCleanup cleanup([&]() {
        pipe2.closeFromGuest();
        if (pipe1.internalPipe != nullptr) {
            pipe1.closeFromGuest();
        } else if (savedPipe1Internal != nullptr) {
            android_pipe_guest_close(savedPipe1Internal, PIPE_CLOSE_GRACEFUL);
            savedPipe1Internal = nullptr;
        }
        unregister_car_connection_callback(&recordConnStateA, &events);
    });

    register_car_connection_callback(&recordConnStateA, &events);

    ASSERT_TRUE(pipe1.connect("qemud:car"));
    savedPipe1Internal = pipe1.internalPipe;
    drainThreadLooper();
    ASSERT_EQ((std::vector<bool>{true}), events);

    // Replacing pipe1 under VirtioVsockPipe detaches pipe1.internalPipe without
    // invoking closeFromGuest(); old client teardown must still complete
    // cleanly.
    ASSERT_TRUE(pipe2.connect("qemud:car"));
    EXPECT_TRUE(pipe1.closedByHost);
    EXPECT_EQ(1, pipe1.closeFromHostCount);
    EXPECT_EQ(nullptr, pipe1.internalPipe);
    EXPECT_EQ((std::vector<bool>{true, false}), events);

    drainThreadLooper();
    EXPECT_EQ((std::vector<bool>{true, false, true}), events);

    const char kOk[] = "ok";
    android_send_car_data(kOk, sizeof(kOk) - 1);
    EXPECT_TRUE(pipe1.hostToGuestBuf.empty());
    EXPECT_EQ("0002ok", pipe2.hostToGuestBuf);

    pipe2.closeFromGuest();
    EXPECT_EQ((std::vector<bool>{true, false, true, false}), events);

    // Even if the underlying pipe is eventually released, no spurious
    // disconnect or double-free occurs.
    if (savedPipe1Internal != nullptr) {
        android_pipe_guest_close(savedPipe1Internal, PIPE_CLOSE_GRACEFUL);
        savedPipe1Internal = nullptr;
    }
    EXPECT_EQ((std::vector<bool>{true, false, true, false}), events);
}

}  // namespace android
