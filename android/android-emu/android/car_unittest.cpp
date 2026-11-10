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
#include <string>

#include "android/car-cluster.h"
#include "android/emulation/android_qemud.h"
#include "android/emulation/testing/TestVmLock.h"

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

}  // namespace

TEST(CarVmLock, SendCarAndClusterDataAcquireVmLock) {
    VmLock* prev = VmLock::set(nullptr);
    EXPECT_FALSE(VmLock::hasInstance());
    register_car_callback(nullptr, nullptr);
    unregister_car_callback(nullptr, nullptr);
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

    android_send_car_cluster_data(reinterpret_cast<const uint8_t*>(kDummyMsg),
                                  sizeof(kDummyMsg));
    EXPECT_EQ(4, testLock.mLockCount);
    EXPECT_EQ(4, testLock.mUnlockCount);

    set_car_cluster_call_back(nullptr);
    EXPECT_EQ(5, testLock.mLockCount);
    EXPECT_EQ(5, testLock.mUnlockCount);
}

TEST(CarCallbackTest, MultipleListenersAndUnregister) {
    TestVmLock testLock;
    android_car_init();
    ASSERT_EQ(0, qemud_multiplexer_connect(qemud_multiplexer, "car", 1));

    std::string receivedA;
    std::string receivedB;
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

    unregister_car_callback(&recordCallbackB, &receivedB);
    qemud_multiplexer_disconnect(qemud_multiplexer, 1);
}

}  // namespace android
