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

}  // namespace
}  // namespace android_gps
