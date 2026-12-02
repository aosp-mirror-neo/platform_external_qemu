// Copyright 2017 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
#include "android/emulation/control/car_data_agent.h"
#include "android/car.h"

void send_car_data(const char* msg, int length) {
    android_send_car_data(msg, length);
}

void set_car_data_call_back(car_callback_t callback, void* context) {
    register_car_callback(callback, context);
}

static const QCarDataAgent carDataAgent = {
        .setCarCallback = set_car_data_call_back,
        .sendCarData = send_car_data,
        .unregisterCarCallback = unregister_car_callback,
        .registerCarConnectionCallback = register_car_connection_callback,
        .unregisterCarConnectionCallback = unregister_car_connection_callback,
        .registerCarSendCallback = register_car_send_callback,
        .unregisterCarSendCallback = unregister_car_send_callback,
};

extern "C" const QCarDataAgent* const gQCarDataAgent = &carDataAgent;
