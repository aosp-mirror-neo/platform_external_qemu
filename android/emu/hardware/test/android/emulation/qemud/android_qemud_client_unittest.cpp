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
#include "android/emulation/android_qemud.h"

#include <errno.h>
#include <gtest/gtest.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "aemu/base/async/ThreadLooper.h"
#include "aemu/base/files/MemStream.h"
#include "android/emulation/SerialLine.h"
#include "android/emulation/qemud/android_qemud_client.h"
#include "android/emulation/qemud/android_qemud_multiplexer.h"
#include "android/emulation/qemud/android_qemud_serial.h"
#include "android/emulation/testing/FakeGuestPipe.h"
#include "android/emulation/testing/TestAndroidPipeDevice.h"
#include "android/emulation/testing/TestVmLock.h"

namespace android {
namespace {

using android::testing::drainThreadLooper;
using android::testing::FakeGuestPipe;
using android::testing::ScopeCleanup;
using android::testing::VsockLikeGuestPipe;

constexpr char kSnapshotTag[] = "QEMUDTST";
constexpr size_t kSnapshotTagLen = sizeof(kSnapshotTag) - 1;
constexpr size_t kHeaderSizeLowByteOffsetAfterTag = 11;
constexpr size_t kPayloadSizeLowByteOffsetAfterTag = 23;
constexpr char kCorruptHeaderSizeByte = static_cast<char>(0xFF);
constexpr int kPartialFramePayloadSize = 8;
constexpr uint8_t kInflatedPayloadSizeByte = 0x40;
constexpr int kSnapshotVersion = 0;
constexpr int kMaxSingleClient = 1;
constexpr int kFramingEnabled = 1;
constexpr int kSerialChannelPrimary = 5;
constexpr int kSerialChannelRecovery = 6;

class RecordingSerialLine : public SerialLine {
public:
    void addHandlers(void* opaque,
                     CanReadFunc canReadFunc,
                     ReadFunc readFunc) override {
        mOpaque = opaque;
        mCanRead = canReadFunc;
        mRead = readFunc;
    }

    int write(const uint8_t* data, int len) override {
        ++mWriteCalls;
        if (data == nullptr) {
            ++mNullWriteCalls;
        } else if (len > 0) {
            mWritten.append(reinterpret_cast<const char*>(data),
                            static_cast<size_t>(len));
        }
        return len;
    }

    void clear() {
        mWritten.clear();
        mWriteCalls = 0;
        mNullWriteCalls = 0;
    }
    const std::string& written() const { return mWritten; }
    int writeCalls() const { return mWriteCalls; }
    int nullWriteCalls() const { return mNullWriteCalls; }

    CSerialLine* cHandle() {
#ifdef _MSC_VER
        // serial_line.cpp casts CSerialLine* directly to SerialLine* via void*
        // on MSVC, without undoing the empty-base pointer offset.
        void* raw = static_cast<SerialLine*>(this);
        return static_cast<CSerialLine*>(raw);
#else
        return this;
#endif
    }

private:
    void* mOpaque = nullptr;
    CanReadFunc mCanRead = nullptr;
    ReadFunc mRead = nullptr;
    std::string mWritten;
    int mWriteCalls = 0;
    int mNullWriteCalls = 0;
};

RecordingSerialLine& getTestSerialLine() {
    static RecordingSerialLine* const kSerial = new RecordingSerialLine();
    return *kSerial;
}

struct ServiceProbeState {
    QemudClient* lastClient = nullptr;
    RecordingSerialLine* serialLine = nullptr;
    std::string writtenBeforeReady;
    int readyCount = 0;
    int closeCount = 0;
    int loadAttempts = 0;
    int failOnLoadAttempt = 0;
    bool lockFreeDuringReady = false;
    bool sendFromReady = false;
    bool closeClientInReady = false;
    bool closeClientInRecv = false;
    bool failClientLoad = false;
    bool closeClientInLoad = false;
    bool replaceExistingClient = false;
    bool disableFramingOnClose = false;
    bool sawCleanPayloadSinkOnClose = false;
    int recvCount = 0;
    int readyCountAtFirstRecv = -1;
};

void onProbeClientRecv(void* opaque,
                       uint8_t* /*msg*/,
                       int /*msglen*/,
                       QemudClient* client) {
    auto* state = static_cast<ServiceProbeState*>(opaque);
    if (state != nullptr) {
        if (state->recvCount == 0) {
            state->readyCountAtFirstRecv = state->readyCount;
        }
        ++state->recvCount;
        if (state->closeClientInRecv && client != nullptr) {
            qemud_client_close(client);
        }
    }
}

void onProbeClientReady(void* opaque) {
    auto* state = static_cast<ServiceProbeState*>(opaque);
    if (state == nullptr) {
        return;
    }
    ++state->readyCount;
    if (state->serialLine != nullptr) {
        state->writtenBeforeReady = state->serialLine->written();
    }
    const bool lockFree = qemud_multiplexer->lock.tryLock();
    if (lockFree) {
        qemud_multiplexer->lock.unlock();
    }
    state->lockFreeDuringReady = lockFree;
    if (state->sendFromReady && state->lastClient != nullptr) {
        const uint8_t kReadyPayload[] = {'r', 'e', 'a', 'd', 'y'};
        qemud_client_send(state->lastClient, kReadyPayload,
                          static_cast<int>(sizeof(kReadyPayload)));
    }
    if (state->closeClientInReady && state->lastClient != nullptr) {
        qemud_client_close(state->lastClient);
    }
}

void onProbeClientClose(void* opaque) {
    auto* state = static_cast<ServiceProbeState*>(opaque);
    if (state != nullptr) {
        ++state->closeCount;
        QemudClient* closingClient = state->lastClient;
        state->lastClient = nullptr;
        if (state->disableFramingOnClose && closingClient != nullptr) {
            state->sawCleanPayloadSinkOnClose =
                    (closingClient->payload->buff == nullptr &&
                     closingClient->payload->size == 0 &&
                     closingClient->payload->used == 0 &&
                     closingClient->need_header == 1);
            qemud_client_set_framing(closingClient, 0);
        }
    }
}

void onProbeClientSave(Stream* f, QemudClient* /*client*/, void* /*opaque*/) {
    stream_write(f, reinterpret_cast<const uint8_t*>(kSnapshotTag),
                 static_cast<int>(kSnapshotTagLen));
}

int onProbeClientLoad(Stream* f, QemudClient* client, void* opaque) {
    uint8_t tag[kSnapshotTagLen] = {};
    if (stream_read(f, tag, static_cast<int>(kSnapshotTagLen)) !=
        static_cast<int>(kSnapshotTagLen)) {
        return -EIO;
    }
    if (memcmp(tag, kSnapshotTag, kSnapshotTagLen) != 0) {
        return -EIO;
    }
    auto* state = static_cast<ServiceProbeState*>(opaque);
    if (state != nullptr) {
        ++state->loadAttempts;
        if (state->closeClientInLoad && client != nullptr) {
            qemud_client_close(client);
        }
        if (state->failClientLoad ||
            (state->failOnLoadAttempt > 0 &&
             state->loadAttempts == state->failOnLoadAttempt)) {
            return -EIO;
        }
    }
    return 0;
}

QemudClient* onProbeServiceConnect(void* opaque,
                                   QemudService* sv,
                                   int channel,
                                   const char* clientParam) {
    auto* state = static_cast<ServiceProbeState*>(opaque);
    if (state != nullptr && state->replaceExistingClient &&
        state->lastClient != nullptr) {
        QemudClient* oldClient = state->lastClient;
        state->lastClient = nullptr;
        qemud_client_close(oldClient);
    }
    QemudClient* client = qemud_client_new(
            sv, channel, clientParam, state, &onProbeClientRecv,
            &onProbeClientClose, &onProbeClientSave, &onProbeClientLoad);
    if (client != nullptr) {
        qemud_client_set_framing(client, kFramingEnabled);
        qemud_client_set_ready_callback(client, &onProbeClientReady);
        if (state != nullptr) {
            state->lastClient = client;
        }
    }
    return client;
}

QemudService* getOrRegisterProbeService(const char* name,
                                        ServiceProbeState* state) {
    QemudService* sv = qemud_service_find(qemud_multiplexer->services, name);
    if (sv == nullptr) {
        sv = qemud_service_register(name, kMaxSingleClient, state,
                                    &onProbeServiceConnect, nullptr, nullptr);
    } else {
        sv->max_clients = kMaxSingleClient;
        sv->serv_opaque = state;
    }
    return sv;
}

bool corruptSavedFrameHeaderSize(base::MemStream::Buffer* buffer) {
    auto it = std::search(buffer->begin(), buffer->end(), kSnapshotTag,
                          kSnapshotTag + kSnapshotTagLen);
    if (it == buffer->end()) {
        return false;
    }
    const size_t patchIndex =
            static_cast<size_t>(std::distance(buffer->begin(), it)) +
            kSnapshotTagLen + kHeaderSizeLowByteOffsetAfterTag;
    if (patchIndex >= buffer->size()) {
        return false;
    }
    (*buffer)[patchIndex] = kCorruptHeaderSizeByte;
    return true;
}

bool inflateSavedFramePayloadSize(base::MemStream::Buffer* buffer,
                                  uint8_t expectedSize,
                                  uint8_t newSize) {
    auto it = std::search(buffer->begin(), buffer->end(), kSnapshotTag,
                          kSnapshotTag + kSnapshotTagLen);
    if (it == buffer->end()) {
        return false;
    }
    const size_t patchIndex =
            static_cast<size_t>(std::distance(buffer->begin(), it)) +
            kSnapshotTagLen + kPayloadSizeLowByteOffsetAfterTag;
    if (patchIndex >= buffer->size() ||
        static_cast<uint8_t>((*buffer)[patchIndex]) != expectedSize) {
        return false;
    }
    (*buffer)[patchIndex] = static_cast<char>(newSize);
    return true;
}

bool corruptSavedSerialChannelToNegative(base::MemStream::Buffer* buffer,
                                         int expectedChannel) {
    auto it = std::search(buffer->begin(), buffer->end(), kSnapshotTag,
                          kSnapshotTag + kSnapshotTagLen);
    if (it == buffer->end()) {
        return false;
    }
    const size_t tagOffset =
            static_cast<size_t>(std::distance(buffer->begin(), it));
    if (tagOffset < 4) {
        return false;
    }
    const size_t channelOffset = tagOffset - 4;
    if ((*buffer)[channelOffset] != 0 || (*buffer)[channelOffset + 1] != 0 ||
        (*buffer)[channelOffset + 2] != 0 ||
        static_cast<uint8_t>((*buffer)[channelOffset + 3]) !=
                static_cast<uint8_t>(expectedChannel)) {
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        (*buffer)[channelOffset + i] = static_cast<char>(0xFF);
    }
    return true;
}

struct PeerReadyTestState;

struct PeerReadyClientCtx {
    PeerReadyTestState* state = nullptr;
    QemudClient* client = nullptr;
    int readyCount = 0;
    int closeCount = 0;
};

struct PeerReadyTestState {
    bool closePeerInReady = false;
    int totalReadyCount = 0;
    QemudClient* closedPeerPtr = nullptr;
    std::vector<std::unique_ptr<PeerReadyClientCtx>> entries;
};

void onPeerReadyClientReady(void* opaque) {
    auto* entry = static_cast<PeerReadyClientCtx*>(opaque);
    if (entry == nullptr || entry->state == nullptr) {
        return;
    }
    ++entry->readyCount;
    ++entry->state->totalReadyCount;
    if (entry->state->closePeerInReady) {
        entry->state->closePeerInReady = false;
        for (const auto& candidate : entry->state->entries) {
            if (candidate.get() != entry && candidate->client != nullptr) {
                entry->state->closedPeerPtr = candidate->client;
                qemud_client_close(candidate->client);
                break;
            }
        }
    }
}

void onPeerReadyClientClose(void* opaque) {
    auto* entry = static_cast<PeerReadyClientCtx*>(opaque);
    if (entry != nullptr) {
        ++entry->closeCount;
        entry->client = nullptr;
    }
}

QemudClient* onPeerReadyServiceConnect(void* opaque,
                                       QemudService* sv,
                                       int channel,
                                       const char* clientParam) {
    auto* state = static_cast<PeerReadyTestState*>(opaque);
    auto entry = std::make_unique<PeerReadyClientCtx>();
    entry->state = state;
    PeerReadyClientCtx* rawEntry = entry.get();
    QemudClient* client =
            qemud_client_new(sv, channel, clientParam, rawEntry, nullptr,
                             &onPeerReadyClientClose, nullptr, nullptr);
    if (client != nullptr) {
        qemud_client_set_framing(client, kFramingEnabled);
        qemud_client_set_ready_callback(client, &onPeerReadyClientReady);
        rawEntry->client = client;
        if (state != nullptr) {
            state->entries.push_back(std::move(entry));
        }
    }
    return client;
}

QemudService* getOrRegisterPeerReadyService(const char* name,
                                            int maxClients,
                                            PeerReadyTestState* state) {
    QemudService* sv = qemud_service_find(qemud_multiplexer->services, name);
    if (sv == nullptr) {
        sv = qemud_service_register(name, maxClients, state,
                                    &onPeerReadyServiceConnect, nullptr,
                                    nullptr);
    } else {
        sv->max_clients = maxClients;
        sv->serv_opaque = state;
    }
    return sv;
}

}  // namespace

TEST(QemudVmLock, SendAndBroadcastAcquireVmLock) {
    TestVmLock myLock;
    EXPECT_EQ(0, myLock.mLockCount);
    EXPECT_EQ(0, myLock.mUnlockCount);

    const uint8_t dummy = 0;
    qemud_client_send(nullptr, &dummy, 1);
    EXPECT_EQ(1, myLock.mLockCount);
    EXPECT_EQ(1, myLock.mUnlockCount);

    qemud_service_broadcast(nullptr, &dummy, 1);
    EXPECT_EQ(2, myLock.mLockCount);
    EXPECT_EQ(2, myLock.mUnlockCount);
}

TEST(QemudSnapshotTest,
     SerialSnapshotRestoreNotifiesReadyOutsideMultiplexerLock) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-serial-restore-test", &state);
    ASSERT_NE(nullptr, sv);

    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        sv->serv_opaque = nullptr;
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-restore-test",
                                           kSerialChannelPrimary));
    EXPECT_EQ(1, state.readyCount);
    EXPECT_TRUE(state.lockFreeDuringReady);
    EXPECT_EQ(1, sv->num_clients);

    base::MemStream snapshotStream;
    auto* cStream = reinterpret_cast<::Stream*>(&snapshotStream);
    qemud_multiplexer_save(qemud_multiplexer, cStream);

    state.readyCount = 0;
    state.closeCount = 0;
    state.lockFreeDuringReady = false;
    state.sendFromReady = true;
    serialLine.clear();

    ASSERT_EQ(0, qemud_multiplexer_load(qemud_multiplexer, cStream,
                                        kSnapshotVersion));
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(1, state.readyCount);
    EXPECT_TRUE(state.lockFreeDuringReady);
    EXPECT_EQ(1, sv->num_clients);
    // Channel 05, 9-byte framed payload ("0005ready"), no "disconnect:05".
    EXPECT_EQ("0500090005ready", serialLine.written());
}

TEST(QemudSnapshotTest,
     FailedSerialSnapshotLoadDisconnectsPartiallyLoadedClient) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-serial-abort-test", &state);
    ASSERT_NE(nullptr, sv);

    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        sv->serv_opaque = nullptr;
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-abort-test",
                                           kSerialChannelPrimary));
    base::MemStream validSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&validSnapshot));
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    // Case 1: clie_load failure triggers abort_serial_load without ready
    // notification or leaked client slots, and suppresses serial disconnect.
    state.readyCount = 0;
    state.closeCount = 0;
    state.failClientLoad = true;
    serialLine.clear();
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&validSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);
    EXPECT_TRUE(serialLine.written().empty());

    // Case 2: corrupted framing header size triggers abort_serial_load.
    state.failClientLoad = false;
    state.closeCount = 0;
    base::MemStream::Buffer corruptedBytes = validSnapshot.buffer();
    ASSERT_TRUE(corruptSavedFrameHeaderSize(&corruptedBytes));
    base::MemStream corruptedSnapshot(std::move(corruptedBytes));
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&corruptedSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(serialLine.written().empty());

    // Case 3: malformed snapshot with negative channel id is rejected before
    // connecting a client (preventing pipe/serial union corruption).
    state.closeCount = 0;
    base::MemStream::Buffer negativeChannelBytes = validSnapshot.buffer();
    ASSERT_TRUE(corruptSavedSerialChannelToNegative(&negativeChannelBytes,
                                                    kSerialChannelPrimary));
    base::MemStream negativeChannelSnapshot(std::move(negativeChannelBytes));
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(
                                    &negativeChannelSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(0, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(serialLine.written().empty());

    // With max_clients == 1, a fresh connect succeeds only if failed loads
    // cleaned up their partially constructed clients.
    EXPECT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-abort-test",
                                           kSerialChannelRecovery));
    EXPECT_EQ(1, state.readyCount);
}

TEST(QemudControlTest,
     ControlRecvConnectAndLegacyConnectNotifyReadyOutsideLockAfterAck) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    state.serialLine = &serialLine;
    state.sendFromReady = true;
    QemudService* sv =
            getOrRegisterProbeService("qemud-ctrl-recv-test", &state);
    ASSERT_NE(nullptr, sv);

#if SUPPORT_LEGACY_QEMUD
    const QemudVersion savedVersion = qemud_multiplexer->serial->version;
#endif
    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
#if SUPPORT_LEGACY_QEMUD
        qemud_multiplexer->serial->version = savedVersion;
#endif
        sv->serv_opaque = nullptr;
    });

    // Normal "connect:<service>:<id>" writes "ok:connect:<id>" before invoking
    // clie_ready outside mult->lock.
    std::string connectCmd = "connect:qemud-ctrl-recv-test:05";
    qemud_multiplexer_control_recv(
            qemud_multiplexer, reinterpret_cast<uint8_t*>(connectCmd.data()),
            static_cast<int>(connectCmd.size()), nullptr);

    EXPECT_EQ(1, state.readyCount);
    EXPECT_TRUE(state.lockFreeDuringReady);
    EXPECT_EQ(1, sv->num_clients);
    // Channel 00, 13-byte payload "ok:connect:05" must already be written
    // before clie_ready runs.
    EXPECT_EQ("00000dok:connect:05", state.writtenBeforeReady);
    // Outbound send inside clie_ready ("0500090005ready") follows the ack.
    EXPECT_EQ("00000dok:connect:050500090005ready", serialLine.written());

    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

#if SUPPORT_LEGACY_QEMUD
    // Legacy "ok:connect:<service>:<id>" notifies clie_ready outside mult->lock
    // without emitting an ack on channel 0.
    state.readyCount = 0;
    state.lockFreeDuringReady = false;
    state.writtenBeforeReady.clear();
    serialLine.clear();
    qemud_multiplexer->serial->version = QEMUD_VERSION_UNKNOWN;

    std::string legacyCmd = "ok:connect:qemud-ctrl-recv-test:06";
    qemud_multiplexer_control_recv(
            qemud_multiplexer, reinterpret_cast<uint8_t*>(legacyCmd.data()),
            static_cast<int>(legacyCmd.size()), nullptr);

    EXPECT_EQ(1, state.readyCount);
    EXPECT_TRUE(state.lockFreeDuringReady);
    EXPECT_EQ(1, sv->num_clients);
    EXPECT_TRUE(state.writtenBeforeReady.empty());
    // Legacy serial header is length-first ("0009" + channel "06" + payload).
    EXPECT_EQ("0009060005ready", serialLine.written());
#endif
}

TEST(QemudSnapshotTest,
     FailedPipeSnapshotLoadDisconnectsPartiallyLoadedClient) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe preSavePipe(1);
    FakeGuestPipe failedLoadPipeA(2);
    FakeGuestPipe failedLoadPipeB(3);
    FakeGuestPipe recoveryPipe(4);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        failedLoadPipeA.closeFromGuest();
        failedLoadPipeB.closeFromGuest();
        recoveryPipe.closeFromGuest();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-pipe-abort-test", &state);
    ASSERT_NE(nullptr, sv);

    ASSERT_TRUE(preSavePipe.connect("qemud:qemud-pipe-abort-test"));
    ASSERT_NE(nullptr, state.lastClient);
    const uint8_t kPendingMsg[] = {'q', 'u', 'e', 'u', 'e', 'd'};
    qemud_client_send(state.lastClient, kPendingMsg,
                      static_cast<int>(sizeof(kPendingMsg)));

    base::MemStream validPipeSnapshot;
    android_pipe_guest_save(preSavePipe.internalPipe,
                            reinterpret_cast<::Stream*>(&validPipeSnapshot));
    preSavePipe.closeFromGuest();
    ASSERT_EQ(0, sv->num_clients);

    // Case 1: clie_load failure invokes abort_pipe_load, freeing loaded pending
    // messages and disconnecting the client without firing clie_ready.
    state.readyCount = 0;
    state.closeCount = 0;
    state.failClientLoad = true;
    char forceClose = 0;
    EXPECT_EQ(nullptr,
              android_pipe_guest_load(
                      reinterpret_cast<::Stream*>(&validPipeSnapshot),
                      &failedLoadPipeA, &forceClose));
    EXPECT_EQ(1, forceClose);
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);

    // Case 2: corrupted framing header size invokes abort_pipe_load.
    state.failClientLoad = false;
    state.closeCount = 0;
    base::MemStream::Buffer corruptedBytes = validPipeSnapshot.buffer();
    ASSERT_TRUE(corruptSavedFrameHeaderSize(&corruptedBytes));
    base::MemStream corruptedPipeSnapshot(std::move(corruptedBytes));
    forceClose = 0;
    EXPECT_EQ(nullptr,
              android_pipe_guest_load(
                      reinterpret_cast<::Stream*>(&corruptedPipeSnapshot),
                      &failedLoadPipeB, &forceClose));
    EXPECT_EQ(1, forceClose);
    drainThreadLooper();
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);

    // Verify the single-client slot is free for subsequent pipe connections.
    EXPECT_TRUE(recoveryPipe.connect("qemud:qemud-pipe-abort-test"));
    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, sv->num_clients);
}

TEST(QemudSnapshotTest,
     PartialMultiClientSerialSnapshotLoadFailureRollsBackEarlierClients) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-serial-rollback-test", &state);
    ASSERT_NE(nullptr, sv);
    sv->max_clients = 2;

    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        sv->serv_opaque = nullptr;
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-rollback-test",
                                           kSerialChannelPrimary));
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-rollback-test",
                                           kSerialChannelRecovery));
    ASSERT_EQ(2, sv->num_clients);

    base::MemStream twoClientSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&twoClientSnapshot));
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    // Fail the 2nd client's clie_load; the 1st already-loaded client must be
    // rolled back so no orphaned client remains without clie_ready.
    state.readyCount = 0;
    state.closeCount = 0;
    state.loadAttempts = 0;
    state.failOnLoadAttempt = 2;
    serialLine.clear();

    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&twoClientSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(2, state.loadAttempts);
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(2, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);
    EXPECT_TRUE(serialLine.written().empty());

    // Both slots are free for subsequent connections.
    state.failOnLoadAttempt = 0;
    EXPECT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-rollback-test",
                                           kSerialChannelPrimary));
    EXPECT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-rollback-test",
                                           kSerialChannelRecovery));
    EXPECT_EQ(2, state.readyCount);
    EXPECT_EQ(2, sv->num_clients);
}

TEST(QemudSnapshotTest,
     SingleClientReplacementDuringSerialSnapshotLoadAvoidsUafOnSuccessAndRollback) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-serial-replace-test", &state);
    ASSERT_NE(nullptr, sv);
    sv->max_clients = 0;  // Unlimited at QEMUD layer, like "car" service.

    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        sv->serv_opaque = nullptr;
    });

    // Capture a snapshot containing 2 serial clients for this service.
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-replace-test",
                                           kSerialChannelPrimary));
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-replace-test",
                                           kSerialChannelRecovery));
    ASSERT_EQ(2, sv->num_clients);

    base::MemStream twoClientSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&twoClientSnapshot));
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    // Case 1: serv_connect closes/frees client 0 when client 1 connects, and
    // client 1 fails clie_load; rollback must not touch the already-freed client.
    state.replaceExistingClient = true;
    state.readyCount = 0;
    state.closeCount = 0;
    state.loadAttempts = 0;
    state.failOnLoadAttempt = 2;
    twoClientSnapshot.rewind();
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&twoClientSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(2, state.loadAttempts);
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(2, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);

    // Case 2: Both clients load, with client 1 replacing/freeing client 0;
    // only the single surviving live client must receive clie_ready.
    state.readyCount = 0;
    state.closeCount = 0;
    state.loadAttempts = 0;
    state.failOnLoadAttempt = 0;
    twoClientSnapshot.rewind();
    EXPECT_EQ(0, qemud_multiplexer_load(
                         qemud_multiplexer,
                         reinterpret_cast<::Stream*>(&twoClientSnapshot),
                         kSnapshotVersion));
    EXPECT_EQ(2, state.loadAttempts);
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(1, sv->num_clients);
}

TEST(QemudSnapshotTest,
     PipeSnapshotLoadDefersReadyAndWakeAndEarlySendFlushesReadyBeforeRecv) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe preSavePipe(10);
    VsockLikeGuestPipe loadedPipe(VsockLikeGuestPipe::vtblNoWake());
    FakeGuestPipe earlySendPipe(11);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        loadedPipe.closeFromGuest();
        earlySendPipe.closeFromGuest();
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-pipe-defer-test", &state);
    ASSERT_NE(nullptr, sv);

    // Capture a snapshot containing a pre-snapshot pending host->guest message.
    ASSERT_TRUE(preSavePipe.connect("qemud:qemud-pipe-defer-test"));
    drainThreadLooper();
    ASSERT_NE(nullptr, state.lastClient);
    const uint8_t kPendingMsg[] = {'q', 'u', 'e', 'u', 'e', 'd'};
    qemud_client_send(state.lastClient, kPendingMsg,
                      static_cast<int>(sizeof(kPendingMsg)));

    base::MemStream pipeSnapshot;
    android_pipe_guest_save(preSavePipe.internalPipe,
                            reinterpret_cast<::Stream*>(&pipeSnapshot));
    preSavePipe.closeFromGuest();

    // Case 1: Load with vtblNoWake (matching VirtIOVSockDev::load()) and
    // sendFromReady=false; neither ready nor PIPE_WAKE_READ may fire during
    // android_pipe_guest_load, and both must deliver once vtblMain is installed.
    state.readyCount = 0;
    state.sendFromReady = false;
    char forceClose = 0;
    loadedPipe.internalPipe = android_pipe_guest_load(
            reinterpret_cast<::Stream*>(&pipeSnapshot), &loadedPipe,
            &forceClose);
    ASSERT_NE(nullptr, loadedPipe.internalPipe);
    EXPECT_EQ(0, forceClose);
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(0, loadedPipe.droppedWakeCount);

    loadedPipe.vtbl = VsockLikeGuestPipe::vtblMain();
    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    EXPECT_NE(0u, loadedPipe.wakeFlags & PIPE_WAKE_READ);
    EXPECT_EQ("0006queued", loadedPipe.hostToGuestBuf);
    loadedPipe.closeFromGuest();

    // Case 2: Guest sends data immediately after connect before the looper runs;
    // _qemudPipe_sendBuffers must flush clie_ready strictly before clie_recv
    // and the later looper tick must not fire clie_ready a second time.
    state.readyCount = 0;
    state.recvCount = 0;
    state.readyCountAtFirstRecv = -1;
    ASSERT_TRUE(earlySendPipe.connect("qemud:qemud-pipe-defer-test"));
    EXPECT_EQ(0, state.readyCount);
    const char kEarlyFrame[] = "0002hi";
    EXPECT_EQ(static_cast<int>(sizeof(kEarlyFrame) - 1),
              earlySendPipe.send(kEarlyFrame, sizeof(kEarlyFrame) - 1));
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.recvCount);
    EXPECT_EQ(1, state.readyCountAtFirstRecv);

    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
}

TEST(QemudPipeCloseTest, HostCloseIsIdempotentAndDropsSubsequentSends) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    VsockLikeGuestPipe pipe;
    VsockLikeGuestPipe replacementPipe;
    void* savedInternalPipe = nullptr;

    ScopeCleanup cleanup([&]() {
        replacementPipe.closeFromGuest();
        if (pipe.internalPipe != nullptr) {
            pipe.closeFromGuest();
        } else if (savedInternalPipe != nullptr) {
            android_pipe_guest_close(savedInternalPipe, PIPE_CLOSE_GRACEFUL);
            savedInternalPipe = nullptr;
        }
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-pipe-host-close-test", &state);
    ASSERT_NE(nullptr, sv);

    ASSERT_TRUE(pipe.connect("qemud:qemud-pipe-host-close-test"));
    drainThreadLooper();
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* client = state.lastClient;
    savedInternalPipe = pipe.internalPipe;

    // NULL message pointer must not crash or queue anything on a live pipe.
    qemud_client_send(client, nullptr, 4);
    EXPECT_EQ(nullptr, client->ProtocolSelector.Pipe.messages);
    EXPECT_TRUE(pipe.hostToGuestBuf.empty());

    // First host-close invokes android_pipe_host_close() once, detaches
    // pipe.internalPipe (matching VirtIOVSockDev::closeFromHostCallback), and
    // synchronously completes clie_close, service removal, and client free so
    // VirtioVsockPipe (which never invokes closeFromGuest after host-close)
    // does not leak client state or wedge max_clients slots.
    qemud_client_close(client);
    EXPECT_TRUE(pipe.closedByHost);
    EXPECT_EQ(1, pipe.closeFromHostCount);
    EXPECT_EQ(nullptr, pipe.internalPipe);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(nullptr, state.lastClient);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);
    EXPECT_FALSE(qemud_client_is_allocated(client));

    // Repeated host-close calls must be no-ops rather than reading freed
    // client memory or invoking android_pipe_host_close() again.
    qemud_client_close(client);
    qemud_client_disconnect(client, 0);
    EXPECT_EQ(1, pipe.closeFromHostCount);
    EXPECT_EQ(1, state.closeCount);

    // Subsequent sends and broadcasts to the host-closed pipe client must not
    // touch freed memory or signal wake.
    pipe.wakeFlags = 0;
    const uint8_t kDropPayload[] = {'d', 'r', 'o', 'p'};
    qemud_client_send(client, kDropPayload,
                      static_cast<int>(sizeof(kDropPayload)));
    qemud_service_broadcast(sv, kDropPayload,
                            static_cast<int>(sizeof(kDropPayload)));
    EXPECT_EQ(0u, pipe.wakeFlags);
    EXPECT_TRUE(pipe.hostToGuestBuf.empty());

    // Because num_clients was decremented on host-close, a replacement client
    // can immediately connect even without closeFromGuest() on the old pipe.
    ASSERT_TRUE(replacementPipe.connect("qemud:qemud-pipe-host-close-test"));
    drainThreadLooper();
    EXPECT_EQ(2, state.readyCount);
    EXPECT_EQ(1, sv->num_clients);
    ASSERT_NE(nullptr, state.lastClient);
    const uint8_t kLivePayload[] = {'o', 'k'};
    qemud_client_send(state.lastClient, kLivePayload,
                      static_cast<int>(sizeof(kLivePayload)));
    EXPECT_EQ("0002ok", replacementPipe.hostToGuestBuf);
}

TEST(QemudPipeCloseTest,
     GoldfishPipeHostCloseAllowsDeferredGuestOpsSaveAndClose) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe pipe(24);
    FakeGuestPipe loadedPipe(25);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        loadedPipe.closeFromGuest();
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-goldfish-host-close-test", &state);
    ASSERT_NE(nullptr, sv);

    ASSERT_TRUE(pipe.connect("qemud:qemud-goldfish-host-close-test"));
    drainThreadLooper();
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* client = state.lastClient;

    const uint8_t kQueued[] = {'q', 'u', 'e', 'u', 'e', 'd'};
    qemud_client_send(client, kQueued, static_cast<int>(sizeof(kQueued)));

    // Host-close frees client state synchronously while the Goldfish hwpipe
    // remains open until the guest issues PIPE_CMD_CLOSE.
    qemud_client_close(client);
    EXPECT_TRUE(pipe.closedByHost);
    EXPECT_EQ(1, pipe.closeFromHostCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_FALSE(qemud_client_is_allocated(client));

    // Deferred guest operations before closeFromGuest must fail/no-op safely.
    const char kFrame[] = "0002hi";
    EXPECT_EQ(-1, pipe.send(kFrame, sizeof(kFrame) - 1));
    EXPECT_EQ(0, state.recvCount);
    EXPECT_TRUE(pipe.recvAll().empty());
    EXPECT_EQ(0u, android_pipe_guest_poll(pipe.internalPipe));

    pipe.wakeFlags = 0;
    android_pipe_guest_wake_on(pipe.internalPipe, PIPE_WAKE_READ);
    EXPECT_EQ(0u, pipe.wakeFlags);

    // Snapshot save/load while awaiting guest close must not crash and must
    // force-close on load.
    base::MemStream closedPipeSnapshot;
    android_pipe_guest_save(pipe.internalPipe,
                            reinterpret_cast<::Stream*>(&closedPipeSnapshot));
    char forceClose = 0;
    EXPECT_EQ(nullptr, android_pipe_guest_load(
                               reinterpret_cast<::Stream*>(&closedPipeSnapshot),
                               &loadedPipe, &forceClose));
    EXPECT_EQ(1, forceClose);

    // Final guest close frees QemudPipe/LegacyPipe without invoking clie_close
    // a second time.
    pipe.closeFromGuest();
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
}

TEST(QemudSnapshotTest,
     TruncatedFramedPayloadLoadResetsSinkBeforeCloseCallback) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe preSavePipe(12);
    FakeGuestPipe failedPipeLoad(13);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        failedPipeLoad.closeFromGuest();
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-truncated-payload-test", &state);
    ASSERT_NE(nullptr, sv);

    // Case 1: Serial snapshot load short payload read must reset payload sink
    // and need_header before abort_serial_load() invokes clie_close().
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-truncated-payload-test",
                                           kSerialChannelPrimary));
    uint8_t partialSerialFrame[] = "0008abcd";
    qemud_multiplexer_serial_recv(
            qemud_multiplexer, kSerialChannelPrimary, partialSerialFrame,
            static_cast<int>(sizeof(partialSerialFrame) - 1));
    ASSERT_NE(nullptr, state.lastClient);
    EXPECT_EQ(0, state.lastClient->need_header);
    EXPECT_EQ(kPartialFramePayloadSize, state.lastClient->payload->size);

    base::MemStream serialSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&serialSnapshot));
    state.disableFramingOnClose = true;
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    base::MemStream::Buffer inflatedSerialBytes = serialSnapshot.buffer();
    ASSERT_TRUE(inflateSavedFramePayloadSize(
            &inflatedSerialBytes,
            static_cast<uint8_t>(kPartialFramePayloadSize),
            kInflatedPayloadSizeByte));
    base::MemStream truncatedSerialSnapshot(std::move(inflatedSerialBytes));

    state.closeCount = 0;
    state.sawCleanPayloadSinkOnClose = false;
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(
                                    &truncatedSerialSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(1, state.closeCount);
    EXPECT_TRUE(state.sawCleanPayloadSinkOnClose);
    EXPECT_EQ(0, sv->num_clients);

    // Case 2: Pipe snapshot load short payload read must reset payload sink
    // and need_header before abort_pipe_load() invokes clie_close().
    ASSERT_TRUE(preSavePipe.connect("qemud:qemud-truncated-payload-test"));
    drainThreadLooper();
    const char kPartialPipeFrame[] = "0008abcd";
    ASSERT_EQ(static_cast<int>(sizeof(kPartialPipeFrame) - 1),
              preSavePipe.send(kPartialPipeFrame,
                               sizeof(kPartialPipeFrame) - 1));
    ASSERT_NE(nullptr, state.lastClient);
    EXPECT_EQ(0, state.lastClient->need_header);
    EXPECT_EQ(kPartialFramePayloadSize, state.lastClient->payload->size);

    base::MemStream pipeSnapshot;
    android_pipe_guest_save(preSavePipe.internalPipe,
                            reinterpret_cast<::Stream*>(&pipeSnapshot));
    preSavePipe.closeFromGuest();
    ASSERT_EQ(0, sv->num_clients);

    base::MemStream::Buffer inflatedPipeBytes = pipeSnapshot.buffer();
    ASSERT_TRUE(inflateSavedFramePayloadSize(
            &inflatedPipeBytes, static_cast<uint8_t>(kPartialFramePayloadSize),
            kInflatedPayloadSizeByte));
    base::MemStream truncatedPipeSnapshot(std::move(inflatedPipeBytes));

    state.closeCount = 0;
    state.sawCleanPayloadSinkOnClose = false;
    char forceClose = 0;
    EXPECT_EQ(nullptr,
              android_pipe_guest_load(
                      reinterpret_cast<::Stream*>(&truncatedPipeSnapshot),
                      &failedPipeLoad, &forceClose));
    EXPECT_EQ(1, forceClose);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_TRUE(state.sawCleanPayloadSinkOnClose);
    EXPECT_EQ(0, sv->num_clients);
}

TEST(QemudSerialSendTest,
     NullOrNonPositivePayloadIsDroppedWithoutWritingHeaders) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-serial-null-send-test", &state);
    ASSERT_NE(nullptr, sv);

#if SUPPORT_LEGACY_QEMUD
    const QemudVersion savedVersion = qemud_multiplexer->serial->version;
    qemud_multiplexer->serial->version = QEMUD_VERSION_NORMAL;
#endif
    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
#if SUPPORT_LEGACY_QEMUD
        qemud_multiplexer->serial->version = savedVersion;
#endif
        sv->serv_opaque = nullptr;
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-null-send-test",
                                           kSerialChannelPrimary));
    ASSERT_NE(nullptr, state.lastClient);
    serialLine.clear();

    const uint8_t kValidPayload[] = {'o', 'k'};
    qemud_client_send(state.lastClient, nullptr, 4);
    qemud_client_send(state.lastClient, kValidPayload, 0);
    qemud_client_send(state.lastClient, kValidPayload, -1);
    qemud_serial_send(qemud_multiplexer->serial, kSerialChannelPrimary, 1,
                      nullptr, 4);
    EXPECT_TRUE(serialLine.written().empty());
    EXPECT_EQ(0, serialLine.writeCalls());
    EXPECT_EQ(0, serialLine.nullWriteCalls());

    qemud_client_send(state.lastClient, kValidPayload,
                      static_cast<int>(sizeof(kValidPayload)));
    EXPECT_EQ("0500060002ok", serialLine.written());
    EXPECT_EQ(0, serialLine.nullWriteCalls());
}

TEST(QemudSnapshotTest, ClientSelfCloseDuringClientLoadAvoidsUafAndDoubleFree) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe preSavePipe(14);
    FakeGuestPipe failedPipeErr(15);
    FakeGuestPipe failedPipeZero(16);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        failedPipeErr.closeFromGuest();
        failedPipeZero.closeFromGuest();
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-self-close-load-test", &state);
    ASSERT_NE(nullptr, sv);

    // Prepare valid serial snapshot.
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-self-close-load-test",
                                           kSerialChannelPrimary));
    base::MemStream serialSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&serialSnapshot));
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    // Serial Case 1: clie_load calls qemud_client_close(c) and returns -EIO.
    state.readyCount = 0;
    state.closeCount = 0;
    state.closeClientInLoad = true;
    state.failClientLoad = true;
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&serialSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);

    // Serial Case 2: clie_load calls qemud_client_close(c) and returns 0.
    state.readyCount = 0;
    state.closeCount = 0;
    state.closeClientInLoad = true;
    state.failClientLoad = false;
    serialSnapshot.rewind();
    EXPECT_EQ(-EIO, qemud_multiplexer_load(
                            qemud_multiplexer,
                            reinterpret_cast<::Stream*>(&serialSnapshot),
                            kSnapshotVersion));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);

    // Prepare valid pipe snapshot with a pending queued message.
    state.closeClientInLoad = false;
    state.failClientLoad = false;
    ASSERT_TRUE(preSavePipe.connect("qemud:qemud-self-close-load-test"));
    drainThreadLooper();
    ASSERT_NE(nullptr, state.lastClient);
    const uint8_t kPendingMsg[] = {'q', 'u', 'e', 'u', 'e', 'd'};
    qemud_client_send(state.lastClient, kPendingMsg,
                      static_cast<int>(sizeof(kPendingMsg)));

    base::MemStream pipeSnapshot;
    android_pipe_guest_save(preSavePipe.internalPipe,
                            reinterpret_cast<::Stream*>(&pipeSnapshot));
    preSavePipe.closeFromGuest();
    ASSERT_EQ(0, sv->num_clients);

    // Pipe Case 1: clie_load calls qemud_client_close(c) and returns -EIO.
    state.readyCount = 0;
    state.closeCount = 0;
    state.closeClientInLoad = true;
    state.failClientLoad = true;
    char forceClose = 0;
    EXPECT_EQ(nullptr, android_pipe_guest_load(
                               reinterpret_cast<::Stream*>(&pipeSnapshot),
                               &failedPipeErr, &forceClose));
    EXPECT_EQ(1, forceClose);
    drainThreadLooper();
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);

    // Pipe Case 2: clie_load calls qemud_client_close(c) and returns 0.
    state.readyCount = 0;
    state.closeCount = 0;
    state.closeClientInLoad = true;
    state.failClientLoad = false;
    pipeSnapshot.rewind();
    forceClose = 0;
    EXPECT_EQ(nullptr, android_pipe_guest_load(
                               reinterpret_cast<::Stream*>(&pipeSnapshot),
                               &failedPipeZero, &forceClose));
    EXPECT_EQ(1, forceClose);
    drainThreadLooper();
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(nullptr, sv->clients);
}

TEST(QemudSnapshotTest,
     SerialSnapshotRestoreClosingPeerInReadySkipsPeerWithoutUaf) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    PeerReadyTestState state;
    QemudService* sv = getOrRegisterPeerReadyService(
            "qemud-serial-peer-ready-close-test", /*maxClients=*/2, &state);
    ASSERT_NE(nullptr, sv);

    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
        sv->serv_opaque = nullptr;
    });

    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-peer-ready-close-test",
                                           kSerialChannelPrimary));
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer,
                                           "qemud-serial-peer-ready-close-test",
                                           kSerialChannelRecovery));
    ASSERT_EQ(2, sv->num_clients);

    base::MemStream twoClientSnapshot;
    qemud_multiplexer_save(qemud_multiplexer,
                           reinterpret_cast<::Stream*>(&twoClientSnapshot));
    qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
    ASSERT_EQ(0, sv->num_clients);

    state.entries.clear();
    state.totalReadyCount = 0;
    state.closedPeerPtr = nullptr;
    state.closePeerInReady = true;
    serialLine.clear();

    ASSERT_EQ(0, qemud_multiplexer_load(
                         qemud_multiplexer,
                         reinterpret_cast<::Stream*>(&twoClientSnapshot),
                         kSnapshotVersion));
    ASSERT_EQ(2u, state.entries.size());
    EXPECT_EQ(1, state.totalReadyCount);
    EXPECT_EQ(1, sv->num_clients);
    ASSERT_NE(nullptr, state.closedPeerPtr);
    EXPECT_FALSE(qemud_client_is_allocated(state.closedPeerPtr));

    PeerReadyClientCtx* surviving = nullptr;
    PeerReadyClientCtx* closed = nullptr;
    for (const auto& entry : state.entries) {
        if (entry->client != nullptr) {
            surviving = entry.get();
        } else {
            closed = entry.get();
        }
    }
    ASSERT_NE(nullptr, surviving);
    ASSERT_NE(nullptr, closed);
    EXPECT_EQ(1, surviving->readyCount);
    EXPECT_EQ(0, surviving->closeCount);
    EXPECT_EQ(0, closed->readyCount);
    EXPECT_EQ(1, closed->closeCount);
    EXPECT_EQ(surviving->client, sv->clients);
    EXPECT_TRUE(qemud_client_is_allocated(surviving->client));
}

TEST(QemudControlTest, ControlRecvConnectFailuresWriteKoWithoutNotifyingReady) {
    TestVmLock testLock;
    RecordingSerialLine& serialLine = getTestSerialLine();
    android_qemud_init(serialLine.cHandle());
    serialLine.clear();

    ServiceProbeState state;
    QemudService* sv =
            getOrRegisterProbeService("qemud-ctrl-fail-test", &state);
    ASSERT_NE(nullptr, sv);

#if SUPPORT_LEGACY_QEMUD
    const QemudVersion savedVersion = qemud_multiplexer->serial->version;
    qemud_multiplexer->serial->version = QEMUD_VERSION_NORMAL;
#endif
    ScopeCleanup cleanup([&]() {
        qemud_multiplexer_disconnect_noncontrol(qemud_multiplexer);
#if SUPPORT_LEGACY_QEMUD
        qemud_multiplexer->serial->version = savedVersion;
#endif
        sv->serv_opaque = nullptr;
    });

    // Unknown service writes ko:connect:<id>:unknown service without
    // clie_ready.
    std::string unknownCmd = "connect:qemud-no-such-service:07";
    qemud_multiplexer_control_recv(
            qemud_multiplexer, reinterpret_cast<uint8_t*>(unknownCmd.data()),
            static_cast<int>(unknownCmd.size()), nullptr);
    EXPECT_EQ("00001dko:connect:07:unknown service", serialLine.written());
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(0, sv->num_clients);

    // Fill the single-client slot, then verify a second connect writes
    // ko:connect:<id>:service busy without invoking clie_ready again.
    serialLine.clear();
    std::string firstCmd = "connect:qemud-ctrl-fail-test:05";
    qemud_multiplexer_control_recv(qemud_multiplexer,
                                   reinterpret_cast<uint8_t*>(firstCmd.data()),
                                   static_cast<int>(firstCmd.size()), nullptr);
    ASSERT_EQ(1, state.readyCount);
    ASSERT_EQ(1, sv->num_clients);

    serialLine.clear();
    std::string busyCmd = "connect:qemud-ctrl-fail-test:08";
    qemud_multiplexer_control_recv(qemud_multiplexer,
                                   reinterpret_cast<uint8_t*>(busyCmd.data()),
                                   static_cast<int>(busyCmd.size()), nullptr);
    EXPECT_EQ("00001ako:connect:08:service busy", serialLine.written());
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, sv->num_clients);
}

TEST(QemudPipeCloseTest, PreReadyHostCloseCancelsReadyAndRejectsGuestSend) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe pipe(20);

    ScopeCleanup cleanup([&]() {
        pipe.closeFromGuest();
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-pipe-preready-close-test", &state);
    ASSERT_NE(nullptr, sv);

    ASSERT_TRUE(pipe.connect("qemud:qemud-pipe-preready-close-test"));
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* client = state.lastClient;
    EXPECT_EQ(0, state.readyCount);

    // Host-close before deferred ready runs cancels the pending ready token
    // and synchronously tears down client state.
    qemud_client_close(client);
    EXPECT_TRUE(pipe.closedByHost);
    EXPECT_EQ(1, pipe.closeFromHostCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_FALSE(qemud_client_is_allocated(client));

    drainThreadLooper();
    EXPECT_EQ(0, state.readyCount);

    // Guest-to-host send on a host-closed pipe must return -1 without invoking
    // clie_recv or clie_ready.
    const char kFrame[] = "0002hi";
    EXPECT_EQ(-1, pipe.send(kFrame, sizeof(kFrame) - 1));
    EXPECT_EQ(0, state.recvCount);
    EXPECT_EQ(0, state.readyCount);

    pipe.closeFromGuest();
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
}

TEST(QemudPipeCloseTest,
     SelfCloseInsidePipeReadySuppressesWakeAndRejectsEarlySend) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    FakeGuestPipe preSavePipe(21);
    FakeGuestPipe loadedPipe(22);
    FakeGuestPipe earlySendPipe(23);

    ScopeCleanup cleanup([&]() {
        preSavePipe.closeFromGuest();
        loadedPipe.closeFromGuest();
        earlySendPipe.closeFromGuest();
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-pipe-ready-self-close-test", &state);
    ASSERT_NE(nullptr, sv);

    // Capture a snapshot containing a pending queued host->guest message.
    ASSERT_TRUE(preSavePipe.connect("qemud:qemud-pipe-ready-self-close-test"));
    drainThreadLooper();
    ASSERT_NE(nullptr, state.lastClient);
    const uint8_t kPendingMsg[] = {'q', 'u', 'e', 'u', 'e', 'd'};
    qemud_client_send(state.lastClient, kPendingMsg,
                      static_cast<int>(sizeof(kPendingMsg)));

    base::MemStream pipeSnapshot;
    android_pipe_guest_save(preSavePipe.internalPipe,
                            reinterpret_cast<::Stream*>(&pipeSnapshot));
    preSavePipe.closeFromGuest();
    ASSERT_EQ(0, sv->num_clients);

    // Case 1: Snapshot restore where onProbeClientReady closes lastClient must
    // suppress PIPE_WAKE_READ in _qemudPipe_deliverReadyLocked().
    state.readyCount = 0;
    state.closeCount = 0;
    state.recvCount = 0;
    state.closeClientInReady = true;
    char forceClose = 0;
    loadedPipe.internalPipe =
            android_pipe_guest_load(reinterpret_cast<::Stream*>(&pipeSnapshot),
                                    &loadedPipe, &forceClose);
    ASSERT_NE(nullptr, loadedPipe.internalPipe);
    EXPECT_EQ(0, forceClose);
    ASSERT_NE(nullptr, state.lastClient);
    ASSERT_NE(nullptr, state.lastClient->ProtocolSelector.Pipe.messages);
    EXPECT_EQ(0u, loadedPipe.wakeFlags);

    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(loadedPipe.closedByHost);
    EXPECT_EQ(1, loadedPipe.closeFromHostCount);
    EXPECT_EQ(0u, loadedPipe.wakeFlags & PIPE_WAKE_READ);

    const char kEarlyFrame[] = "0002hi";
    EXPECT_EQ(-1, loadedPipe.send(kEarlyFrame, sizeof(kEarlyFrame) - 1));
    EXPECT_EQ(0, state.recvCount);
    loadedPipe.closeFromGuest();
    EXPECT_EQ(1, state.closeCount);
    ASSERT_EQ(0, sv->num_clients);

    // Case 2: Early guest pipe.send() flushes clie_ready; self-close inside
    // clie_ready must suppress wake and return -1 from _qemudPipe_sendBuffers()
    // without invoking clie_recv.
    state.readyCount = 0;
    state.closeCount = 0;
    state.recvCount = 0;
    state.closeClientInReady = true;
    ASSERT_TRUE(
            earlySendPipe.connect("qemud:qemud-pipe-ready-self-close-test"));
    EXPECT_EQ(0, state.readyCount);
    EXPECT_EQ(-1, earlySendPipe.send(kEarlyFrame, sizeof(kEarlyFrame) - 1));
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_EQ(0, state.recvCount);
    EXPECT_TRUE(earlySendPipe.closedByHost);
    EXPECT_EQ(1, earlySendPipe.closeFromHostCount);
    EXPECT_EQ(0u, earlySendPipe.wakeFlags & PIPE_WAKE_READ);

    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    earlySendPipe.closeFromGuest();
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
}

namespace {

// Models HostGoldfishPipeDevice when VmLock is held: closeFromHostCallback()
// synchronously calls android_pipe_guest_close() inline on the same stack.
struct InlineGuestClosePipe {
    static void closeFromHostCallback(void* hwpipe) {
        auto* self = static_cast<InlineGuestClosePipe*>(hwpipe);
        self->closedByHost = true;
        ++self->closeFromHostCount;
        if (self->internalPipe != nullptr) {
            void* toClose = self->internalPipe;
            self->internalPipe = nullptr;
            android_pipe_guest_close(toClose, PIPE_CLOSE_GRACEFUL);
        }
    }
    static void signalWakeCallback(void* hwpipe, unsigned flags) {
        static_cast<InlineGuestClosePipe*>(hwpipe)->wakeFlags |= flags;
    }
    static int getPipeIdCallback(void* hwpipe) {
        return static_cast<InlineGuestClosePipe*>(hwpipe)->pipeId;
    }

    static constexpr AndroidPipeHwFuncs kVtbl = {
            &closeFromHostCallback,
            &signalWakeCallback,
            &getPipeIdCallback,
    };

    const AndroidPipeHwFuncs* vtbl = &kVtbl;
    int pipeId = 0;
    void* internalPipe = nullptr;
    bool closedByHost = false;
    int closeFromHostCount = 0;
    unsigned wakeFlags = 0;

    explicit InlineGuestClosePipe(int id) : pipeId(id) {}

    bool connect(const char* service) {
        return android::testing::connectGuestPipe(this, &internalPipe, service);
    }

    int send(const char* data, size_t size) {
        AndroidPipeBuffer buf = {
                reinterpret_cast<uint8_t*>(const_cast<char*>(data)),
                size,
        };
        return android_pipe_guest_send(&internalPipe, &buf, 1);
    }

    void closeFromGuest() {
        if (internalPipe != nullptr) {
            void* toClose = internalPipe;
            internalPipe = nullptr;
            android_pipe_guest_close(toClose, PIPE_CLOSE_GRACEFUL);
        }
    }
};

}  // namespace

TEST(QemudPipeCloseTest,
     InlineGuestCloseDuringReadyAndRecvAvoidsPipeAndClientUaf) {
    TestAndroidPipeDevice pipeDevice;
    RecordingSerialLine& serialLine = getTestSerialLine();
    ServiceProbeState state;
    QemudService* sv = nullptr;
    InlineGuestClosePipe readyPipe(30);
    InlineGuestClosePipe earlySendPipe(31);
    InlineGuestClosePipe recvClosePipe(32);

    ScopeCleanup cleanup([&]() {
        readyPipe.closeFromGuest();
        earlySendPipe.closeFromGuest();
        recvClosePipe.closeFromGuest();
        drainThreadLooper();
        if (sv != nullptr) {
            sv->serv_opaque = nullptr;
        }
    });

    android_qemud_init(serialLine.cHandle());
    sv = getOrRegisterProbeService("qemud-inline-guest-close-test", &state);
    ASSERT_NE(nullptr, sv);

    // Case 1: Deferred looper ready (_qemudPipe_deliverReadyLocked) where
    // clie_ready sends a message and closes the client, triggering inline
    // android_pipe_guest_close() -> _qemudPipe_closeFromGuest().
    state.readyCount = 0;
    state.closeCount = 0;
    state.sendFromReady = true;
    state.closeClientInReady = true;
    ASSERT_TRUE(readyPipe.connect("qemud:qemud-inline-guest-close-test"));
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* readyClient = state.lastClient;

    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(readyPipe.closedByHost);
    EXPECT_EQ(1, readyPipe.closeFromHostCount);
    EXPECT_EQ(nullptr, readyPipe.internalPipe);
    EXPECT_FALSE(qemud_client_is_allocated(readyClient));

    // Case 2: Early guest pipe.send() (_qemudPipe_sendBuffers) flushes ready;
    // clie_ready triggers inline android_pipe_guest_close().
    // _qemudPipe_sendBuffers must keep QemudPipe alive until it observes
    // guest_closed and returns -1.
    state.readyCount = 0;
    state.closeCount = 0;
    state.recvCount = 0;
    state.sendFromReady = false;
    state.closeClientInReady = true;
    ASSERT_TRUE(earlySendPipe.connect("qemud:qemud-inline-guest-close-test"));
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* earlyClient = state.lastClient;

    const char kFrame[] = "0002hi";
    EXPECT_EQ(-1, earlySendPipe.send(kFrame, sizeof(kFrame) - 1));
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, state.recvCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(earlySendPipe.closedByHost);
    EXPECT_EQ(1, earlySendPipe.closeFromHostCount);
    EXPECT_EQ(nullptr, earlySendPipe.internalPipe);
    EXPECT_FALSE(qemud_client_is_allocated(earlyClient));

    drainThreadLooper();
    EXPECT_EQ(1, state.readyCount);
    EXPECT_EQ(1, state.closeCount);

    // Case 3: clie_recv closes the client mid-multi-frame buffer, triggering
    // inline android_pipe_guest_close(). qemud_client_recv() must break cleanly
    // without delivering the second frame or touching freed pipe/client memory.
    state.readyCount = 0;
    state.closeCount = 0;
    state.recvCount = 0;
    state.closeClientInReady = false;
    state.closeClientInRecv = true;
    ASSERT_TRUE(recvClosePipe.connect("qemud:qemud-inline-guest-close-test"));
    drainThreadLooper();
    ASSERT_EQ(1, state.readyCount);
    ASSERT_NE(nullptr, state.lastClient);
    QemudClient* recvClient = state.lastClient;

    const char kTwoFrames[] = "0002hi0002yo";
    EXPECT_EQ(static_cast<int>(sizeof(kTwoFrames) - 1),
              recvClosePipe.send(kTwoFrames, sizeof(kTwoFrames) - 1));
    EXPECT_EQ(1, state.recvCount);
    EXPECT_EQ(1, state.closeCount);
    EXPECT_EQ(0, sv->num_clients);
    EXPECT_TRUE(recvClosePipe.closedByHost);
    EXPECT_EQ(1, recvClosePipe.closeFromHostCount);
    EXPECT_EQ(nullptr, recvClosePipe.internalPipe);
    EXPECT_FALSE(qemud_client_is_allocated(recvClient));
}

}  // namespace android
