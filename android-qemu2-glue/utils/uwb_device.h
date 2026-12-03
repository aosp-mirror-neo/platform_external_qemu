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

#pragma once

#include <cstddef>
#include <string_view>

#include "aemu/base/memory/ScopedPtr.h"
#include "android/avd/info.h"

namespace android::qemu2 {

/**
 * @brief Returns whether the guest UWB device should attach as a
 * `virtserialport` instead of a `virtconsole`.
 *
 * Android 37.2 (26Q4) SDK zips omit `vendor-build.prop`, so
 * `ro.vendor.uwb.dev` is missing. Pre-cutover 37.2 builds in 260804-260820
 * (including 37.2_r04 `CP41.260814.003.B1`) expect `virtconsole` (`/dev/hvc2`);
 * 260821+ switched to `/dev/uwb0`, and earlier 26Q4 builds were 37.1, so dates
 * outside `[260804, 260821)` fall through to `virtserialport`.
 *
 * @param vendor_uwb_dev Value of `ro.vendor.uwb.dev` (empty if absent).
 * @param sdk_full Full SDK version string (e.g. `"37.2"`).
 * @param build_id Build ID string (e.g. `"CP41.260831.015"`).
 * @return True to attach `virtserialport`, false to attach `virtconsole`.
 */
constexpr bool UseUwbVirtserialport(std::string_view vendor_uwb_dev,
                                    std::string_view sdk_full,
                                    std::string_view build_id) {
    if (!vendor_uwb_dev.empty()) {
        return vendor_uwb_dev == "/dev/uwb0";
    }
    if (sdk_full != "37.2") {
        return false;
    }
    const std::size_t dot = build_id.find('.');
    if (dot == std::string_view::npos) {
        return true;
    }
    const std::string_view rest = build_id.substr(dot + 1);
    const std::string_view date = rest.substr(0, rest.find('.'));
    if (date.size() != 6) {
        return true;
    }
    int yymmdd = 0;
    for (const char c : date) {
        if (c < '0' || c > '9') {
            return true;
        }
        yymmdd = yymmdd * 10 + (c - '0');
    }
    return yymmdd < 260804 || yymmdd >= 260821;
}

/**
 * @brief Returns whether the given AVD should attach UWB as `virtserialport`.
 *
 * Reads `ro.vendor.uwb.dev` from vendor build properties, and `ro.build.id`
 * plus `ro.build.version.sdk_full` (falling back to
 * `ro.system.build.version.sdk_full`) from build properties.
 *
 * @param avd Loaded AVD metadata.
 * @return True to attach `virtserialport`, false to attach `virtconsole`.
 */
inline bool UseUwbVirtserialport(const AvdInfo& avd) {
    const android::base::ScopedCPtr<char> uwb_dev(
            avdInfo_getVendorBuildPropertyString(&avd, "ro.vendor.uwb.dev"));
    android::base::ScopedCPtr<char> sdk_full(
            avdInfo_getBuildPropertyString(&avd, "ro.build.version.sdk_full"));
    if (!sdk_full || sdk_full.get()[0] == '\0') {
        sdk_full.reset(avdInfo_getBuildPropertyString(
                &avd, "ro.system.build.version.sdk_full"));
    }
    const android::base::ScopedCPtr<char> build_id(
            avdInfo_getBuildPropertyString(&avd, "ro.build.id"));
    return UseUwbVirtserialport(uwb_dev ? uwb_dev.get() : "",
                                sdk_full ? sdk_full.get() : "",
                                build_id ? build_id.get() : "");
}

}  // namespace android::qemu2
