// Copyright (C) 2022 The Android Open Source Project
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
#pragma once

#include <grpcpp/grpcpp.h>

#include "android/console.h"
#include "android/emulation/control/car_data_agent.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

grpc::Service* getCarService(const AndroidConsoleAgents* agents);
grpc::Service* getCarServiceWithAgent(const QCarDataAgent* carDataAgent);

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
