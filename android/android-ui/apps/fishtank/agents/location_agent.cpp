// Copyright (C) 2025 The Android Open Source Project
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
#include "fishtank_agents.h"

#include <cstddef>

#include "android/console.h"
#include "android/emulation/control/location_agent.h"
#include "emulator_controller.pb.h"
#include "host-common/hw-config.h"

static android::emulation::control::GpsState gGpsState;

namespace {

bool isControlClientReady(
        const std::shared_ptr<
                android::emulation::control::EmulatorControlClient>& client) {
    return client != nullptr && client->client() != nullptr &&
           client->service() != nullptr;
}

}  // namespace

const QAndroidLocationAgent sFishtankQAndroidLocationAgent = {
        .gpsIsSupported = []() -> bool {
            return (bool)getConsoleAgents()->settings->hw()->hw_gps;
        },
        .gpsSendLoc =
                [](double lat,
                   double lon,
                   double alt,
                   double speed,
                   double bearing,
                   int n_sv,
                   const struct timeval* tv) {
                    gGpsState.set_latitude(lat);
                    gGpsState.set_longitude(lon);
                    gGpsState.set_altitude(alt);
                    gGpsState.set_speed(speed);
                    gGpsState.set_bearing(bearing);
                    gGpsState.set_satellites(n_sv);
                    getGlobalControlClient()->setGpsAsync(gGpsState);
                },
        .gpsGetLoc =
                [](double* lat,
                   double* lon,
                   double* alt,
                   double* speed,
                   double* bearing,
                   int* n_sv) {
                    auto gps = getGlobalControlClient()->getGps();
                    if (!gps.ok()) {
                        return -1;
                    }
                    if (lat) {
                        *lat = gps->latitude();
                    }
                    if (lon) {
                        *lon = gps->longitude();
                    }
                    if (alt) {
                        *alt = gps->altitude();
                    }
                    if (speed) {
                        *speed = gps->speed();
                    }
                    if (bearing) {
                        *bearing = gps->bearing();
                    }
                    if (n_sv) {
                        *n_sv = gps->satellites();
                    }
                    return 0;
                },
        .gpsSendNmea =
                [](const char* nmea) {
                    NOT_IMPLEMENTED(
                            "QAndroidLocationAgent.gpsSendNmea(nmea: "
                            "%s)",
                            nmea);
                },
        .gpsSendGnss =
                [](const char* gnss) {
                    NOT_IMPLEMENTED(
                            "QAndroidLocationAgent.gpsSendGnss(gnss: "
                            "%s)",
                            gnss);
                },
        .gpsSetPassiveUpdate =
                [](bool passive) {
                    NOT_IMPLEMENTED(
                            "QAndroidLocationAgent.gpsSetPassiveUpdate("
                            "passive:"
                            " %d)",
                            passive);
                },
        .gpsGetPassiveUpdate =
                []() {
                    NOT_IMPLEMENTED(
                            "QAndroidLocationAgent."
                            "gpsGetPassiveUpdate");
                    return false;
                },
        .gpsEnableGnssGrpcV1 =
                []() {
                    NOT_IMPLEMENTED(
                            "QAndroidLocationAgent."
                            "gpsEnableGnssGrpcV1");
                },
        .gpsGetGpsSignal =
                []() {
                    auto client = getGlobalControlClient();
                    if (!isControlClientReady(client)) {
                        dwarning(
                                "FishtankAgents (Location): Failed to query "
                                "GPS signal state because the global gRPC "
                                "control client is not initialized; defaulting "
                                "signal to enabled. Wait for the emulator gRPC "
                                "connection to finish starting.");
                        return true;
                    }
                    auto gps = client->getGps();
                    if (!gps.ok()) {
                        dwarning(
                                "FishtankAgents (Location): Failed to query "
                                "GPS signal state via getGps (%s); defaulting "
                                "signal to enabled. Verify that the emulator "
                                "gRPC server is reachable.",
                                gps.status().ToString().c_str());
                        return true;
                    }
                    // Emulators that cannot toggle the signal always have one.
                    return !gps->has_signal_enabled() || gps->signal_enabled();
                },
        .gpsSetGpsSignal =
                [](bool has_signal) {
                    const char* target_state =
                            has_signal ? "enabled" : "disabled";
                    auto client = getGlobalControlClient();
                    if (!isControlClientReady(client)) {
                        derror("FishtankAgents (Location): Failed to set GPS "
                               "signal to %s because the global gRPC control "
                               "client is not initialized. Retry after the "
                               "emulator gRPC connection is established.",
                               target_state);
                        return;
                    }
                    // Resend the current fix synchronously so only the signal
                    // changes and immediate reads see the updated state.
                    auto gps = client->getGps();
                    if (!gps.ok()) {
                        derror("FishtankAgents (Location): Failed to read "
                               "current GPS fix via getGps before setting GPS "
                               "signal to %s (%s). Verify that the emulator "
                               "gRPC server is reachable.",
                               target_state, gps.status().ToString().c_str());
                        return;
                    }
                    if (!gps->has_signal_enabled()) {
                        dwarning(
                                "FishtankAgents (Location): Cannot set GPS "
                                "signal to %s because the connected emulator "
                                "does not support toggling the GPS signal "
                                "(getGps returned no signal_enabled). Use an "
                                "emulator build that includes the GPS signal "
                                "switch.",
                                target_state);
                        return;
                    }
                    gps->set_signal_enabled(has_signal);
                    auto context = client->client()->newContext();
                    google::protobuf::Empty reply;
                    const auto status = client->service()->setGps(context.get(),
                                                                  *gps, &reply);
                    if (!status.ok()) {
                        derror("FishtankAgents (Location): Failed to set GPS "
                               "signal to %s via setGps (%s). Verify "
                               "that the emulator gRPC server is reachable.",
                               target_state,
                               android::emulation::control::
                                       ConvertGrpcStatusToAbseilStatus(status)
                                               .ToString()
                                               .c_str());
                    }
                },
};
