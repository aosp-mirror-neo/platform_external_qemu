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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>

#include "android/android-ui/apps/fishtank/fishtank_agents.h"
#include "android/emulation/control/location_agent.h"
#include "android/emulation/control/utils/EmulatorControlClient.h"
#include "emulator_controller_mock.grpc.pb.h"

// Defined in test_client_setup.cpp
extern std::shared_ptr<android::emulation::control::EmulatorControlClient>
        gTestControlClient;

namespace {

using android::emulation::control::EmulatorControlClient;
using android::emulation::control::EmulatorTestClient;
using android::emulation::control::GpsState;
using android::emulation::control::MockEmulatorControllerStub;
using testing::_;
using testing::DoubleNear;
using testing::Return;

constexpr double kTestLatitude = 37.422;
constexpr double kTestLongitude = -122.084;
constexpr double kTestAltitude = 15.5;
constexpr double kTestSpeed = 3.2;
constexpr double kTestBearing = 180.0;
constexpr int kTestSatellites = 7;
constexpr double kCoordinateTolerance = 1e-6;

class LocationAgentTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto mockStub = std::make_unique<MockEmulatorControllerStub>();
        mMockStub = mockStub.get();

        auto testClient = std::make_shared<EmulatorTestClient>();
        gTestControlClient = std::make_shared<EmulatorControlClient>(
                testClient, mockStub.release());

        mAgent = &sFishtankQAndroidLocationAgent;
    }

    void TearDown() override { gTestControlClient.reset(); }

    MockEmulatorControllerStub* mMockStub = nullptr;
    const QAndroidLocationAgent* mAgent = nullptr;
};

TEST_F(LocationAgentTest, GetGpsSignalDefaultsToEnabledWhenClientNull) {
    gTestControlClient.reset();

    EXPECT_TRUE(mAgent->gpsGetGpsSignal());
}

TEST_F(LocationAgentTest,
       GetGpsSignalDefaultsToEnabledWhenClientMissingStubOrChannel) {
    gTestControlClient =
            std::make_shared<EmulatorControlClient>(nullptr, nullptr);

    EXPECT_TRUE(mAgent->gpsGetGpsSignal());
}

TEST_F(LocationAgentTest, GetGpsSignalDefaultsToEnabledWhenRpcFails) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce(Return(::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                            "Backend unreachable")));

    EXPECT_TRUE(mAgent->gpsGetGpsSignal());
}

TEST_F(LocationAgentTest, GetGpsSignalDefaultsToEnabledWhenFieldUnset) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_latitude(kTestLatitude);
                response->set_longitude(kTestLongitude);
                return ::grpc::Status::OK;
            });

    EXPECT_TRUE(mAgent->gpsGetGpsSignal());
}

TEST_F(LocationAgentTest, GetGpsSignalReturnsBackendSignalState) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_signal_enabled(false);
                return ::grpc::Status::OK;
            })
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_signal_enabled(true);
                return ::grpc::Status::OK;
            });

    EXPECT_FALSE(mAgent->gpsGetGpsSignal());
    EXPECT_TRUE(mAgent->gpsGetGpsSignal());
}

TEST_F(LocationAgentTest, SetGpsSignalNoOpsWhenClientUninitialized) {
    gTestControlClient.reset();
    mAgent->gpsSetGpsSignal(false);

    gTestControlClient =
            std::make_shared<EmulatorControlClient>(nullptr, nullptr);
    mAgent->gpsSetGpsSignal(true);
}

TEST_F(LocationAgentTest, SetGpsSignalSkipsSetGpsWhenGetGpsFails) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce(Return(::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                            "Backend unreachable")));
    EXPECT_CALL(*mMockStub, setGps(_, _, _)).Times(0);

    mAgent->gpsSetGpsSignal(false);
}

TEST_F(LocationAgentTest,
       SetGpsSignalSkipsSetGpsWhenEmulatorCannotToggleSignal) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_latitude(kTestLatitude);
                return ::grpc::Status::OK;
            });
    EXPECT_CALL(*mMockStub, setGps(_, _, _)).Times(0);

    mAgent->gpsSetGpsSignal(false);
}

TEST_F(LocationAgentTest, SetGpsSignalPreservesExistingFixFields) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_latitude(kTestLatitude);
                response->set_longitude(kTestLongitude);
                response->set_altitude(kTestAltitude);
                response->set_speed(kTestSpeed);
                response->set_bearing(kTestBearing);
                response->set_satellites(kTestSatellites);
                response->set_signal_enabled(true);
                return ::grpc::Status::OK;
            });

    GpsState captured;
    EXPECT_CALL(*mMockStub, setGps(_, _, _))
            .WillOnce([&captured](::grpc::ClientContext* /*context*/,
                                  const GpsState& request,
                                  ::google::protobuf::Empty* /*response*/) {
                captured = request;
                return ::grpc::Status::OK;
            });

    mAgent->gpsSetGpsSignal(false);

    EXPECT_THAT(captured.latitude(),
                DoubleNear(kTestLatitude, kCoordinateTolerance));
    EXPECT_THAT(captured.longitude(),
                DoubleNear(kTestLongitude, kCoordinateTolerance));
    EXPECT_THAT(captured.altitude(),
                DoubleNear(kTestAltitude, kCoordinateTolerance));
    EXPECT_THAT(captured.speed(), DoubleNear(kTestSpeed, kCoordinateTolerance));
    EXPECT_THAT(captured.bearing(),
                DoubleNear(kTestBearing, kCoordinateTolerance));
    EXPECT_EQ(captured.satellites(), kTestSatellites);
    EXPECT_TRUE(captured.has_signal_enabled());
    EXPECT_FALSE(captured.signal_enabled());
}

TEST_F(LocationAgentTest, SetGpsSignalHandlesRpcFailureGracefully) {
    EXPECT_CALL(*mMockStub, getGps(_, _, _))
            .WillOnce([](::grpc::ClientContext* /*context*/,
                         const ::google::protobuf::Empty& /*request*/,
                         GpsState* response) {
                response->set_signal_enabled(true);
                return ::grpc::Status::OK;
            });
    EXPECT_CALL(*mMockStub, setGps(_, _, _))
            .WillOnce(Return(::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                            "Backend unreachable")));

    mAgent->gpsSetGpsSignal(false);
}

}  // namespace
