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

#include "android/emulation/control/car_data_agent.h"

const QCarDataAgent sFishtankQCarDataAgent = {
        .setCarCallback = [](car_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.setCarCallback(cb: %p, opaque: %p)", cb, opaque); },
        .sendCarData = [](const char* data, int size) { NOT_IMPLEMENTED("QCarDataAgent.sendCarData(data: %s, size: %d)", data, size); },
        .unregisterCarCallback = [](car_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.unregisterCarCallback(cb: %p, opaque: %p)", cb, opaque); },
        .registerCarConnectionCallback = [](car_connection_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.registerCarConnectionCallback(cb: %p, opaque: %p)", cb, opaque); },
        .unregisterCarConnectionCallback = [](car_connection_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.unregisterCarConnectionCallback(cb: %p, opaque: %p)", cb, opaque); },
        .registerCarSendCallback = [](car_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.registerCarSendCallback(cb: %p, opaque: %p)", cb, opaque); },
        .unregisterCarSendCallback = [](car_callback_t cb, void* opaque) { NOT_IMPLEMENTED("QCarDataAgent.unregisterCarSendCallback(cb: %p, opaque: %p)", cb, opaque); },
};
