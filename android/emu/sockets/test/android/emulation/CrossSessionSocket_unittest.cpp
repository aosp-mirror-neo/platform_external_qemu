// Copyright 2018 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/emulation/CrossSessionSocket.h"

#include "aemu/base/files/InplaceStream.h"
#include "aemu/base/sockets/SocketUtils.h"

#include <cstring>
#include <gtest/gtest.h>

namespace android {
namespace emulation {

TEST(CrossSessionSocket, ReclaimWithoutRegister) {
    CrossSessionSocket::clearRecycleSockets();
    const int kUnknownFd = 1;
    EXPECT_FALSE(CrossSessionSocket::reclaimSocket(kUnknownFd).valid());
}

TEST(CrossSessionSocket, Recycle) {
    CrossSessionSocket::clearRecycleSockets();
    int fd = base::socketCreateTcp4();
    CrossSessionSocket socket(fd);
    EXPECT_TRUE(socket.valid());
    CrossSessionSocket::registerForRecycle(socket.fd());
    CrossSessionSocket::recycleSocket(std::move(socket));
    EXPECT_FALSE(socket.valid());
    CrossSessionSocket recycled = CrossSessionSocket::reclaimSocket(fd);
    EXPECT_TRUE(recycled.valid());
    EXPECT_EQ(recycled.fd(), fd);
    CrossSessionSocket::clearRecycleSockets();
}

TEST(CrossSessionSocket, ReclaimTwice) {
    CrossSessionSocket::clearRecycleSockets();
    int fd = base::socketCreateTcp4();
    CrossSessionSocket socket(fd);
    EXPECT_TRUE(socket.valid());
    CrossSessionSocket::registerForRecycle(socket.fd());
    CrossSessionSocket::recycleSocket(std::move(socket));
    CrossSessionSocket::reclaimSocket(fd);
    CrossSessionSocket recycled = CrossSessionSocket::reclaimSocket(fd);
    EXPECT_FALSE(recycled.valid());
    CrossSessionSocket::clearRecycleSockets();
}

TEST(CrossSessionSocket, RecycleWithoutRegister) {
    CrossSessionSocket::clearRecycleSockets();
    int fd = base::socketCreateTcp4();
    CrossSessionSocket socket(fd);
    EXPECT_TRUE(socket.valid());
    CrossSessionSocket::recycleSocket(std::move(socket));
    EXPECT_TRUE(socket.valid());
    CrossSessionSocket recycled = CrossSessionSocket::reclaimSocket(fd);
    EXPECT_FALSE(recycled.valid());
    CrossSessionSocket::clearRecycleSockets();
}

// BUG: 173703455
TEST(CrossSessionSocket, DISABLED_DrainStale) {
    const char* kContents = "Stale text";
    const int kContentSize = strlen(kContents) + 1;
    // Make buffer slightly larger so that it can catch if there are
    // unexpected extra bits written to the buffer.
    const int kBufferSize = kContentSize + 10;
    // Number of bytes going to be written into the snapshot
    const int kSnapshotSize = kBufferSize + 4;
    CrossSessionSocket::clearRecycleSockets();

    int fd1, fd2;
    int ret = base::socketCreatePair(&fd1, &fd2);
    EXPECT_EQ(0, ret);
    CrossSessionSocket socket(fd1);
    CrossSessionSocket::registerForRecycle(socket.fd());

    ssize_t sendSize = base::socketSend(fd2, kContents, kContentSize);
    EXPECT_EQ(kContentSize, sendSize);
    socket.drainSocket(CrossSessionSocket::DrainBehavior::AppendToBuffer);
    char snapshotBuffer[kSnapshotSize];
    base::InplaceStream snapshotStream(snapshotBuffer, kSnapshotSize);
    socket.onSave(&snapshotStream);

    CrossSessionSocket::recycleSocket(std::move(socket));
    CrossSessionSocket socket2 = CrossSessionSocket::reclaimSocket(fd1);
    socket2.onLoad(&snapshotStream);

    char readbackBuffer[kBufferSize];
    ssize_t readSize = socket2.readStaleData(readbackBuffer, kBufferSize);
    EXPECT_EQ(kContentSize, readSize);
    EXPECT_EQ(0, memcmp(kContents, readbackBuffer, kContentSize));

    // fd1 will be closed automatically
    base::socketClose(fd2);
    CrossSessionSocket::clearRecycleSockets();
}

} // namespace emulation
} // namespace android

#ifndef __STDC_LIMIT_MACROS
#define __STDC_LIMIT_MACROS
#endif
#include "android/sdk-controller-socket.h"
#include "android/utils/looper.h"
#include "android/utils/sockets.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

namespace {

constexpr int32_t kSdkCtlPacketSig = 0x53444B43;
constexpr int32_t kSdkCtlPacketMessage = 1;
constexpr int32_t kSdkCtlPacketQueryResponse = 3;
constexpr char kTestServiceName[] = "test-service";

struct SdkCtlTestState {
    bool connected = false;
    bool failedAfterHeader = false;
    bool quitOnConnected = false;
    bool messageReceived = false;
    int messageType = 0;
    int messageSize = 0;
    bool portStatusReceived = false;
    bool quitOnPortStatus = false;
    SdkCtlPortStatus portStatus = SDKCTL_PORT_DISCONNECTED;
    bool querySucceeded = false;
};

static AsyncIOAction onTestSocketConnection(void* opaque,
                                            SDKCtlSocket* sdkctl,
                                            AsyncIOState status) {
    auto* state = static_cast<SdkCtlTestState*>(opaque);
    if (status == ASIO_STATE_SUCCEEDED) {
        state->connected = true;
        if (state->quitOnConnected) {
            looper_forceQuit(looper_getForThread());
        }
        return ASIO_ACTION_DONE;
    }
    if (status == ASIO_STATE_FAILED && state->connected) {
        state->failedAfterHeader = true;
        looper_forceQuit(looper_getForThread());
        return ASIO_ACTION_ABORT;
    }
    return ASIO_ACTION_DONE;
}

static void onTestPortConnection(void* opaque,
                                 SDKCtlSocket* sdkctl,
                                 SdkCtlPortStatus status) {
    auto* state = static_cast<SdkCtlTestState*>(opaque);
    state->portStatus = status;
    state->portStatusReceived = true;
    if (status == SDKCTL_HANDSHAKE_UNKNOWN_RESPONSE) {
        state->failedAfterHeader = true;
        looper_forceQuit(looper_getForThread());
    } else if (state->quitOnPortStatus) {
        looper_forceQuit(looper_getForThread());
    }
}

static void onTestMessage(void* opaque,
                          SDKCtlSocket* sdkctl,
                          SDKCtlMessage* message,
                          int msg_type,
                          void* msg_data,
                          int msg_size) {
    auto* state = static_cast<SdkCtlTestState*>(opaque);
    state->messageReceived = true;
    state->messageType = msg_type;
    state->messageSize = msg_size;
    looper_forceQuit(looper_getForThread());
}

static AsyncIOAction onTestQuery(void* opaque,
                                 SDKCtlQuery* query,
                                 AsyncIOState status) {
    auto* state = static_cast<SdkCtlTestState*>(opaque);
    if (status == ASIO_STATE_SUCCEEDED) {
        state->querySucceeded = true;
        looper_forceQuit(looper_getForThread());
    }
    return ASIO_ACTION_DONE;
}

struct SdkCtlTestConnection {
    Looper* looper = nullptr;
    int serverFd = -1;
    int peerFd = -1;
    SDKCtlSocket* sdkctl = nullptr;
    SdkCtlTestState state;

    ~SdkCtlTestConnection() {
        if (sdkctl != nullptr) {
            sdkctl_socket_disconnect(sdkctl);
            sdkctl_socket_release(sdkctl);
        }
        if (peerFd >= 0) {
            socket_close(peerFd);
        }
        if (serverFd >= 0) {
            socket_close(serverFd);
        }
    }
};

static bool recvAllFromPeer(Looper* looper,
                            int peerFd,
                            uint8_t* buf,
                            size_t len) {
    size_t received = 0;
    for (int i = 0; i < 200 && received < len; ++i) {
        int n = socket_recv(peerFd, buf + received,
                            static_cast<int>(len - received));
        if (n > 0) {
            received += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return false;
        }
        looper_runWithDeadline(looper, looper_now(looper) + 10);
    }
    return received == len;
}

static void sendChunked(Looper* looper,
                        int peerFd,
                        const uint8_t* data,
                        const std::vector<size_t>& chunks) {
    size_t offset = 0;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const int chunkLen = static_cast<int>(chunks[i]);
        ASSERT_EQ(chunkLen, socket_send(peerFd, data + offset, chunkLen));
        offset += chunks[i];
        if (i + 1 < chunks.size()) {
            looper_runWithDeadline(looper, looper_now(looper) + 25);
        }
    }
}

static void connectAndCompleteHandshake(SdkCtlTestConnection* conn) {
    conn->looper = looper_getForThread();
    ASSERT_NE(nullptr, conn->looper);

    conn->serverFd = socket_loopback4_server(0, SOCKET_STREAM);
    ASSERT_GE(conn->serverFd, 0);
    SockAddress addr;
    ASSERT_EQ(0, socket_get_address(conn->serverFd, &addr));
    const int port = sock_address_get_port(&addr);
    ASSERT_GT(port, 0);

    conn->state.quitOnConnected = true;
    conn->sdkctl = sdkctl_socket_new(
            1000, kTestServiceName, onTestSocketConnection,
            onTestPortConnection, onTestMessage, &conn->state);
    ASSERT_NE(nullptr, conn->sdkctl);

    sdkctl_socket_connect(conn->sdkctl, port, 1000);

    for (int i = 0; i < 50 && conn->peerFd < 0; ++i) {
        looper_runWithDeadline(conn->looper, looper_now(conn->looper) + 10);
        conn->peerFd = socket_accept_any(conn->serverFd);
    }
    ASSERT_GE(conn->peerFd, 0);
    socket_set_nodelay(conn->peerFd);

    for (int i = 0; i < 50 && !conn->state.connected; ++i) {
        looper_runWithDeadline(conn->looper, looper_now(conn->looper) + 10);
    }
    ASSERT_TRUE(conn->state.connected);

    // Drain 1-byte endianness + 20-byte SDKCtlQueryHeader + service name.
    constexpr size_t kHandshakeReqSize = 1 + 20 + sizeof(kTestServiceName) - 1;
    uint8_t handshakeReq[kHandshakeReqSize];
    ASSERT_TRUE(recvAllFromPeer(conn->looper, conn->peerFd, handshakeReq,
                                sizeof(handshakeReq)));

    int32_t queryId = 0;
    std::memcpy(&queryId, handshakeReq + 1 + 12, sizeof(queryId));

    const int32_t handshakeReply[5] = {
            kSdkCtlPacketSig, static_cast<int32_t>(sizeof(handshakeReply)),
            kSdkCtlPacketQueryResponse, queryId, 0};
    conn->state.quitOnPortStatus = true;
    ASSERT_EQ(static_cast<int>(sizeof(handshakeReply)),
              socket_send(conn->peerFd, handshakeReply,
                          static_cast<int>(sizeof(handshakeReply))));
    for (int i = 0; i < 50 && !conn->state.portStatusReceived &&
                    !conn->state.failedAfterHeader;
         ++i) {
        looper_runWithDeadline(conn->looper, looper_now(conn->looper) + 10);
    }
    ASSERT_FALSE(conn->state.failedAfterHeader);
    ASSERT_TRUE(conn->state.portStatusReceived);
    ASSERT_EQ(SDKCTL_HANDSHAKE_CONNECTED, conn->state.portStatus);
    conn->state.quitOnPortStatus = false;
}

static void expectHeaderRejected(const void* payload, size_t payloadSize) {
    Looper* looper = looper_getForThread();
    ASSERT_NE(nullptr, looper);

    int serverFd = socket_loopback4_server(0, SOCKET_STREAM);
    ASSERT_GE(serverFd, 0);
    SockAddress addr;
    ASSERT_EQ(0, socket_get_address(serverFd, &addr));
    int port = sock_address_get_port(&addr);
    ASSERT_GT(port, 0);

    SdkCtlTestState state;
    SDKCtlSocket* sdkctl =
            sdkctl_socket_new(1000, "test-service", onTestSocketConnection,
                              onTestPortConnection, onTestMessage, &state);
    ASSERT_NE(nullptr, sdkctl);

    sdkctl_socket_connect(sdkctl, port, 1000);

    int peerFd = -1;
    for (int i = 0; i < 50 && peerFd < 0; ++i) {
        looper_runWithDeadline(looper, looper_now(looper) + 10);
        peerFd = socket_accept_any(serverFd);
    }
    ASSERT_GE(peerFd, 0);

    for (int i = 0; i < 50 && !state.connected; ++i) {
        looper_runWithDeadline(looper, looper_now(looper) + 10);
    }
    EXPECT_TRUE(state.connected);

    EXPECT_EQ(static_cast<int>(payloadSize),
              socket_send(peerFd, payload, static_cast<int>(payloadSize)));

    looper_runWithDeadline(looper, looper_now(looper) + 500);
    EXPECT_TRUE(state.failedAfterHeader);

    sdkctl_socket_disconnect(sdkctl);
    sdkctl_socket_release(sdkctl);
    socket_close(peerFd);
    socket_close(serverFd);
}

TEST(SdkControllerSocket, RejectsUnderflowPacketSize) {
    // Packet size = 0 (< sizeof(SDKCtlPacketHeader) == 12)
    const int32_t headerSize0[3] = {0x53444B43, 0, 1};
    expectHeaderRejected(headerSize0, sizeof(headerSize0));

    // Message packet (type = 1) with size = 12 (< sizeof(SDKCtlMessageHeader) == 16)
    const int32_t msgHeaderSize12[3] = {0x53444B43, 12, 1};
    expectHeaderRejected(msgHeaderSize12, sizeof(msgHeaderSize12));

    // Query reply packet (type = 3) with size = 12 (< sizeof(SDKCtlQueryReplyHeader) == 16)
    const int32_t replyHeaderSize12[3] = {0x53444B43, 12, 3};
    expectHeaderRejected(replyHeaderSize12, sizeof(replyHeaderSize12));

    // Unknown packet type (type = 99) with size = 12
    const int32_t unknownTypeSize12[3] = {0x53444B43, 12, 99};
    expectHeaderRejected(unknownTypeSize12, sizeof(unknownTypeSize12));

    // Handshake query reply (type = 3, query_id = 1) with size = 16
    // (0 bytes of response payload)
    const int32_t emptyHandshakeReply[4] = {0x53444B43, 16, 3, 1};
    expectHeaderRejected(emptyHandshakeReply, sizeof(emptyHandshakeReply));

    // Handshake query reply (type = 3, query_id = 1) with size = 17
    // (1 byte of response payload < sizeof(int))
    const int32_t truncatedHandshakeReply[5] = {0x53444B43, 17, 3, 1, 0};
    expectHeaderRejected(truncatedHandshakeReply, 17);
}

TEST(SdkControllerSocket, ReceivesChunkedMessagePacket) {
    SdkCtlTestConnection conn;
    ASSERT_NO_FATAL_FAILURE(connectAndCompleteHandshake(&conn));

    // 16-byte message packet: 12-byte SDKCtlPacketHeader + 4-byte msg_type.
    // Split both the header (4 + 8) and body (1 + 1 + 2) across multiple reads
    // to exercise ASIO_STATE_CONTINUES in _on_sdkctl_io_dispatcher_io.
    const int32_t packet[4] = {kSdkCtlPacketSig, 16, kSdkCtlPacketMessage, 42};
    const std::vector<size_t> chunks = {4, 8, 1, 1, 2};
    ASSERT_NO_FATAL_FAILURE(
            sendChunked(conn.looper, conn.peerFd,
                        reinterpret_cast<const uint8_t*>(packet), chunks));

    for (int i = 0;
         i < 50 && !conn.state.messageReceived && !conn.state.failedAfterHeader;
         ++i) {
        looper_runWithDeadline(conn.looper, looper_now(conn.looper) + 10);
    }
    EXPECT_FALSE(conn.state.failedAfterHeader);
    EXPECT_TRUE(conn.state.messageReceived);
    EXPECT_EQ(42, conn.state.messageType);
    EXPECT_EQ(0, conn.state.messageSize);
}

struct SdkCtlQueryDeleter {
    void operator()(SDKCtlQuery* query) const { sdkctl_query_release(query); }
};

TEST(SdkControllerSocket, ReceivesChunkedQueryReply) {
    void* respBuf = nullptr;
    struct FreeOnExit {
        void** ptr;
        ~FreeOnExit() { std::free(*ptr); }
    } respGuard{&respBuf};
    uint32_t respSize = 0;

    SdkCtlTestConnection conn;
    ASSERT_NO_FATAL_FAILURE(connectAndCompleteHandshake(&conn));

    std::unique_ptr<SDKCtlQuery, SdkCtlQueryDeleter> query(
            sdkctl_query_build_and_send(conn.sdkctl, 7, 0, nullptr, &respBuf,
                                        &respSize, onTestQuery, &conn.state,
                                        3000));
    ASSERT_NE(nullptr, query.get());

    uint8_t queryReq[20];
    ASSERT_TRUE(recvAllFromPeer(conn.looper, conn.peerFd, queryReq,
                                sizeof(queryReq)));
    int32_t queryId = 0;
    std::memcpy(&queryId, queryReq + 12, sizeof(queryId));

    constexpr char kExpectedPayload[] = "0123456789abcdef-chunked";
    constexpr size_t kPayloadLen = sizeof(kExpectedPayload) - 1;
    uint8_t reply[16 + kPayloadLen];
    const int32_t replyHdr[4] = {kSdkCtlPacketSig,
                                 static_cast<int32_t>(sizeof(reply)),
                                 kSdkCtlPacketQueryResponse, queryId};
    std::memcpy(reply, replyHdr, sizeof(replyHdr));
    std::memcpy(reply + sizeof(replyHdr), kExpectedPayload, kPayloadLen);

    // Split packet header (5 + 7), query_id (2 + 2), and reply payload
    // (6 + 6 + 6 + 6) across ASIO_STATE_CONTINUES transitions.
    const std::vector<size_t> chunks = {5, 9, 8, 6, 6, 6};
    ASSERT_NO_FATAL_FAILURE(
            sendChunked(conn.looper, conn.peerFd, reply, chunks));

    for (int i = 0;
         i < 50 && !conn.state.querySucceeded && !conn.state.failedAfterHeader;
         ++i) {
        looper_runWithDeadline(conn.looper, looper_now(conn.looper) + 10);
    }
    EXPECT_FALSE(conn.state.failedAfterHeader);
    EXPECT_TRUE(conn.state.querySucceeded);
    EXPECT_EQ(static_cast<uint32_t>(kPayloadLen), respSize);
    ASSERT_NE(nullptr, respBuf);
    EXPECT_EQ(0, std::memcmp(respBuf, kExpectedPayload, kPayloadLen));
}

TEST(SdkControllerSocket, HandlesDisconnectDuringPartialPacketRead) {
    SdkCtlTestConnection conn;
    ASSERT_NO_FATAL_FAILURE(connectAndCompleteHandshake(&conn));

    // Deliver the first 4 bytes of a 12-byte packet header so the reader
    // enters ASIO_STATE_STARTED, then close the peer so the EOF wakeup enters
    // ASIO_STATE_CONTINUES before socket_recv returns 0.
    const int32_t partialHeader = kSdkCtlPacketSig;
    ASSERT_EQ(static_cast<int>(sizeof(partialHeader)),
              socket_send(conn.peerFd, &partialHeader,
                          static_cast<int>(sizeof(partialHeader))));
    looper_runWithDeadline(conn.looper, looper_now(conn.looper) + 25);

    socket_close(conn.peerFd);
    conn.peerFd = -1;

    looper_runWithDeadline(conn.looper, looper_now(conn.looper) + 500);
    EXPECT_TRUE(conn.state.failedAfterHeader);
}

}  // namespace
