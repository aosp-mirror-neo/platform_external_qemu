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
#include "android/gps.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "android/emulation/SerialLine.h"
#include "android/emulation/testing/TestVmLock.h"

namespace android_gps {
namespace {

using ::testing::HasSubstr;
using ::testing::Not;

TEST(GpsVmLock, SendAndRefreshAcquireVmLock) {
    android::VmLock* prev = android::VmLock::set(nullptr);
    EXPECT_FALSE(android::VmLock::hasInstance());
    android_gps_refresh();
    EXPECT_FALSE(android::VmLock::hasInstance());
    android::VmLock::set(prev);

    android::TestVmLock testLock;
    EXPECT_EQ(0, testLock.mLockCount);
    EXPECT_EQ(0, testLock.mUnlockCount);

    android_gps_send_nmea("$GPGGA,test");
    EXPECT_EQ(1, testLock.mLockCount);
    EXPECT_EQ(1, testLock.mUnlockCount);

    android_gps_send_gnss("test_gnss");
    EXPECT_EQ(2, testLock.mLockCount);
    EXPECT_EQ(2, testLock.mUnlockCount);

    android_gps_refresh();
    EXPECT_EQ(3, testLock.mLockCount);
    EXPECT_EQ(3, testLock.mUnlockCount);
}

// Records the NMEA sentences that the GPS driver sends to the guest.
class CapturingSerialLine : public android::SerialLine {
public:
    void addHandlers(void* /*opaque*/,
                     CanReadFunc /*canReadFunc*/,
                     ReadFunc /*readFunc*/) override {}

    int write(const uint8_t* data, int len) override {
        mOutput.append(reinterpret_cast<const char*>(data), len);
        return len;
    }

    CSerialLine* cHandle() {
#ifdef _MSC_VER
        // serial_line.cpp casts CSerialLine* directly to SerialLine* via void*
        // on MSVC, without undoing the empty-base pointer offset.
        void* raw = static_cast<android::SerialLine*>(this);
        return static_cast<CSerialLine*>(raw);
#else
        return this;
#endif
    }

    const std::string& output() const { return mOutput; }
    void clear() { mOutput.clear(); }

private:
    std::string mOutput;
};

class GpsSignalTest : public ::testing::Test {
protected:
    void SetUp() override {
        mPreviousLine = android_gps_serial_line;
        android_gps_serial_line = mLine.cHandle();
    }

    void TearDown() override {
        android_gps_set_gps_signal(true);
        android_gps_serial_line = mPreviousLine;
    }

    // Sends a fix west of Greenwich, so the GGA fix quality and satellite
    // count directly follow ",W,".
    void sendLocation(int satellites) {
        timeval time = {};
        android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, satellites,
                                  &time);
    }

    CapturingSerialLine mLine;
    CSerialLine* mPreviousLine = nullptr;
};

TEST_F(GpsSignalTest, SignalIsEnabledByDefault) {
    EXPECT_TRUE(android_gps_get_gps_signal());
}

TEST_F(GpsSignalTest, ReturnsLastSignalState) {
    android_gps_set_gps_signal(false);
    EXPECT_FALSE(android_gps_get_gps_signal());

    android_gps_set_gps_signal(true);
    EXPECT_TRUE(android_gps_get_gps_signal());
}

TEST_F(GpsSignalTest, EnabledSignalSendsFixWithSatelliteCount) {
    sendLocation(8);

    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",W,1,8,"));
    EXPECT_THAT(mLine.output(), HasSubstr("$GPRMC,"));
}

TEST_F(GpsSignalTest, DisabledSignalSendsNoFix) {
    android_gps_set_gps_signal(false);

    sendLocation(8);

    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",W,0,0,"));
    EXPECT_THAT(mLine.output(), Not(HasSubstr("$GPRMC")));
}

TEST_F(GpsSignalTest, ReenabledSignalSendsFixAgain) {
    android_gps_set_gps_signal(false);
    android_gps_set_gps_signal(true);

    sendLocation(4);

    EXPECT_THAT(mLine.output(), HasSubstr(",W,1,4,"));
    EXPECT_THAT(mLine.output(), HasSubstr("$GPRMC,"));
}

TEST_F(GpsSignalTest, ClampsSatelliteCountToGgaRange) {
    sendLocation(-3);
    sendLocation(250);

    EXPECT_THAT(mLine.output(), HasSubstr(",W,1,0,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",W,1,99,"));
}

TEST_F(GpsSignalTest, LocationObserversFireWithoutClobberingSingleCallback) {
    struct ScopedObserver {
        uint64_t id = 0;
        ~ScopedObserver() {
            if (id != 0) {
                android_gps_remove_location_observer(id);
            }
        }
    };
    struct ScopedLegacyCallback {
        ~ScopedLegacyCallback() {
            android_gps_register_location_callback(nullptr);
        }
    } legacyGuard;

    static int sLegacyCalls = 0;
    sLegacyCalls = 0;
    android_gps_register_location_callback([]() { ++sLegacyCalls; });

    int obs1Calls = 0;
    int obs2Calls = 0;
    auto onNotify = [](void* ctx) { ++(*static_cast<int*>(ctx)); };
    ScopedObserver obs1{
            android_gps_add_location_observer(&obs1Calls, onNotify)};
    ScopedObserver obs2{
            android_gps_add_location_observer(&obs2Calls, onNotify)};
    ASSERT_NE(obs1.id, 0u);
    ASSERT_NE(obs2.id, 0u);
    EXPECT_EQ(android_gps_add_location_observer(nullptr, nullptr), 0u);

    // Removing 0 or an unknown ID is a safe no-op.
    android_gps_remove_location_observer(0);
    android_gps_remove_location_observer(999999u);

    sendLocation(8);
    EXPECT_EQ(sLegacyCalls, 1);
    EXPECT_EQ(obs1Calls, 1);
    EXPECT_EQ(obs2Calls, 1);

    // Signal change notifies observers (and redundant set does not).
    android_gps_set_gps_signal(false);
    EXPECT_EQ(obs1Calls, 2);
    EXPECT_EQ(obs2Calls, 2);
    android_gps_set_gps_signal(false);
    EXPECT_EQ(obs1Calls, 2);

    android_gps_remove_location_observer(obs1.id);
    android_gps_remove_location_observer(obs1.id);  // Double removal is safe.
    obs1.id = 0;
    android_gps_set_gps_signal(true);
    EXPECT_EQ(obs1Calls, 2);
    EXPECT_EQ(obs2Calls, 3);
}

TEST_F(GpsSignalTest, FormatsUtcDateAndTimeSafelyForEpochAndKnownDates) {
    // 2023-11-14T22:13:20Z -> HHMMSS=221320, DDMMYY=141123.
    struct timeval tv;
    tv.tv_sec = 1700000000;
    tv.tv_usec = 0;
    android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,221320,"));
    EXPECT_THAT(mLine.output(), HasSubstr("$GPRMC,221320,A,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",141123,"));

    // Unix epoch 0 -> 1970-01-01T00:00:00Z -> HHMMSS=000000, DDMMYY=010170.
    mLine.clear();
    tv.tv_sec = 0;
    android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,000000,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",010170,"));

    // Negative pre-epoch timestamp: -1 -> 1969-12-31T23:59:59Z -> 235959 /
    // 311269 (exercises negative day floor adjustment).
    mLine.clear();
    tv.tv_sec = -1;
    android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,235959,"));
    EXPECT_THAT(mLine.output(), HasSubstr("$GPRMC,235959,A,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",311269,"));

    // Leap day: 2024-02-29T00:00:00Z -> HHMMSS=000000, DDMMYY=290224.
    mLine.clear();
    tv.tv_sec = 1709164800;
    android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
    EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,000000,"));
    EXPECT_THAT(mLine.output(), HasSubstr(",290224,"));

    // Post-2038 and far-future (year 10000) timestamps on platforms with 64-bit
    // timeval::tv_sec (Windows uses 32-bit signed long in struct timeval).
    if constexpr (sizeof(tv.tv_sec) >= sizeof(int64_t)) {
        // 2038-01-19T03:14:08Z -> HHMMSS=031408, DDMMYY=190138.
        mLine.clear();
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(int64_t{2147483648LL});
        android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
        EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,031408,"));
        EXPECT_THAT(mLine.output(), HasSubstr("$GPRMC,031408,A,"));
        EXPECT_THAT(mLine.output(), HasSubstr(",190138,"));

        // 10000-01-01T00:00:00Z -> HHMMSS=000000, DDMMYY=010100.
        mLine.clear();
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(int64_t{253402300800LL});
        android_gps_send_location(37.422, -122.084, 10.0, 0.0, 0.0, 6, &tv);
        EXPECT_THAT(mLine.output(), HasSubstr("$GPGGA,000000,"));
        EXPECT_THAT(mLine.output(), HasSubstr(",010100,"));
    }
}

}  // namespace
}  // namespace android_gps
